#pragma once

#include "Config.h"
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <tlhelp32.h>
#include <algorithm>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Pryslo {

namespace detail {

inline bool GrantSidStringsAccess(
    const wchar_t* path,
    const wchar_t* const* sidStrings,
    size_t sidCount,
    bool isDirectory,
    DWORD accessMask)
{
    std::vector<PSID> sids;
    sids.reserve(sidCount);
    for (size_t i = 0; i < sidCount; ++i) {
        PSID pSid = nullptr;
        if (ConvertStringSidToSidW(sidStrings[i], &pSid) && pSid) {
            sids.push_back(pSid);
        }
    }
    if (sids.empty()) return false;

    PACL pOldDacl = nullptr;
    PSECURITY_DESCRIPTOR pSD = nullptr;
    DWORD err = GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &pOldDacl, nullptr, &pSD);
    if (err != ERROR_SUCCESS) {
        for (PSID s : sids) LocalFree(s);
        return false;
    }

    std::vector<EXPLICIT_ACCESS_W> ea(sids.size());
    for (size_t i = 0; i < sids.size(); ++i) {
        ea[i].grfAccessPermissions = accessMask;
        ea[i].grfAccessMode = GRANT_ACCESS;
        ea[i].grfInheritance = isDirectory ? SUB_CONTAINERS_AND_OBJECTS_INHERIT : NO_INHERITANCE;
        ea[i].Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea[i].Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
        ea[i].Trustee.ptstrName = reinterpret_cast<LPWSTR>(sids[i]);
    }

    PACL pNewDacl = nullptr;
    err = SetEntriesInAclW(static_cast<ULONG>(ea.size()), ea.data(), pOldDacl, &pNewDacl);
    if (err == ERROR_SUCCESS) {
        err = SetNamedSecurityInfoW(const_cast<LPWSTR>(path), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
            nullptr, nullptr, pNewDacl, nullptr);
        LocalFree(pNewDacl);
    }

    if (pSD) LocalFree(pSD);
    for (PSID s : sids) LocalFree(s);
    return err == ERROR_SUCCESS;
}

} // namespace detail

// Grants read/exec (or requested mask) to BOTH standard AppContainer (ALL APPLICATION PACKAGES)
// and LPAC (ALL RESTRICTED APPLICATION PACKAGES) across Windows 10/11 LockApp variants.
inline bool GrantAppContainerAccess(const wchar_t* path, bool isDirectory, DWORD accessMask = GENERIC_READ | GENERIC_EXECUTE)
{
    static constexpr const wchar_t* kAppPkgSids[] = {
        L"S-1-15-2-1", // ALL APPLICATION PACKAGES
        L"S-1-15-2-2"  // ALL RESTRICTED APPLICATION PACKAGES (LPAC)
    };
    return detail::GrantSidStringsAccess(path, kAppPkgSids, ARRAYSIZE(kAppPkgSids), isDirectory, accessMask);
}

// Grants access to BUILTIN\Users so non-admin user sessions can modify configs/media created by SYSTEM service.
inline bool GrantUsersAccess(const wchar_t* path, bool isDirectory, DWORD accessMask)
{
    static constexpr const wchar_t* kUsersSid[] = { L"S-1-5-32-545" };
    return detail::GrantSidStringsAccess(path, kUsersSid, ARRAYSIZE(kUsersSid), isDirectory, accessMask);
}

inline bool EnablePrivilege(const wchar_t* privName)
{
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken)) {
        return false;
    }
    TOKEN_PRIVILEGES tp{};
    bool ok = false;
    if (LookupPrivilegeValueW(nullptr, privName, &tp.Privileges[0].Luid)) {
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ok = (AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), nullptr, nullptr) != FALSE) &&
             (GetLastError() == ERROR_SUCCESS);
    }
    CloseHandle(hToken);
    return ok;
}

inline void EnsurePrysloDirectories()
{
    CreateDirectoryW(kDataDir, nullptr);
    GrantAppContainerAccess(kDataDir, true, GENERIC_READ | GENERIC_EXECUTE);
    // Allow standard users to create/update non-binary files under ProgramData\Pryslo even if LocalSystem created it
    GrantUsersAccess(kDataDir, false, FILE_GENERIC_READ | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_GENERIC_EXECUTE);

    CreateDirectoryW(kLogsDir, nullptr);
    GrantAppContainerAccess(kLogsDir, true, GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE);
    GrantUsersAccess(kLogsDir, true, GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE);

    const wchar_t* logFiles[] = { kPayloadLogPath, kDesktopLogPath, kServiceLogPath };
    for (const wchar_t* lf : logFiles) {
        HANDLE h = CreateFileW(lf, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            if (GetFileSizeEx(h, &sz) && sz.QuadPart > 1024 * 1024) {
                // Keep log files bounded over months of service operation without disk churn during playback
                SetFilePointer(h, 0, nullptr, FILE_BEGIN);
                SetEndOfFile(h);
            }
            CloseHandle(h);
            GrantAppContainerAccess(lf, false, GENERIC_READ | GENERIC_WRITE);
            GrantUsersAccess(lf, false, GENERIC_READ | GENERIC_WRITE);
        }
    }
}

inline std::wstring GetSiblingPath(const wchar_t* fileName)
{
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir(exePath);
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) {
        dir.resize(pos + 1);
    }
    return dir + fileName;
}

struct ProcessMatch {
    DWORD pid = 0;
    DWORD sessionId = 0;
};

inline std::vector<ProcessMatch> FindAllProcessesByName(const wchar_t* procName, DWORD targetSessionId = 0xFFFFFFFF)
{
    std::vector<ProcessMatch> matches;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return matches;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, procName) == 0) {
                DWORD sid = 0;
                bool gotSid = (ProcessIdToSessionId(pe.th32ProcessID, &sid) != FALSE);
                if (targetSessionId != 0xFFFFFFFF && (!gotSid || sid != targetSessionId)) {
                    continue;
                }
                matches.push_back({ pe.th32ProcessID, gotSid ? sid : 0 });
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return matches;
}

inline DWORD FindProcessIdByName(const wchar_t* procName, DWORD* outSessionId = nullptr, DWORD targetSessionId = 0xFFFFFFFF)
{
    auto matches = FindAllProcessesByName(procName, targetSessionId);
    if (matches.empty()) return 0;
    if (outSessionId) *outSessionId = matches[0].sessionId;
    return matches[0].pid;
}

enum class ProcessActivityState {
    NotFound,
    Active,
    AllSuspended,
    Unknown
};

namespace nt {

struct UnicodeString {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
};

struct ClientId {
    HANDLE UniqueProcess;
    HANDLE UniqueThread;
};

struct SystemThreadInfo {
    LARGE_INTEGER Reserved1[3];
    ULONG Reserved2;
    PVOID StartAddress;
    ClientId ClientId;
    LONG Priority;
    LONG BasePriority;
    ULONG Reserved3;
    ULONG ThreadState; // 5 == Waiting
    ULONG WaitReason;  // 5 == Suspended, 37 == WrSuspended
};

struct SystemProcessInfo {
    ULONG NextEntryOffset;
    ULONG NumberOfThreads;
    BYTE Reserved1[48];
    UnicodeString ImageName;
    LONG BasePriority;
    HANDLE UniqueProcessId;
    PVOID Reserved2;
    ULONG HandleCount;
    ULONG SessionId;
    PVOID Reserved3;
    SIZE_T PeakVirtualSize;
    SIZE_T VirtualSize;
    ULONG Reserved4;
    SIZE_T PeakWorkingSetSize;
    SIZE_T WorkingSetSize;
    PVOID Reserved5;
    SIZE_T QuotaPagedPoolUsage;
    PVOID Reserved6;
    SIZE_T QuotaNonPagedPoolUsage;
    SIZE_T PagefileUsage;
    SIZE_T PeakPagefileUsage;
    SIZE_T PrivatePageCount;
    LARGE_INTEGER Reserved7[6];
};

using PFN_NT_QUERY_SYSTEM_INFORMATION = LONG(WINAPI*)(ULONG, PVOID, ULONG, PULONG);

} // namespace nt

// Detects PLM-suspended UWP processes (all threads in WaitReason Suspended/Freeze) so we never inject into a frozen process.
inline ProcessActivityState GetProcessActivityState(DWORD pid)
{
    static auto pNtQuery = reinterpret_cast<nt::PFN_NT_QUERY_SYSTEM_INFORMATION>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
    if (!pNtQuery) return ProcessActivityState::Unknown;

    ULONG bufSize = 512 * 1024;
    std::vector<BYTE> buf;
    LONG status = -1;
    for (int attempt = 0; attempt < 5; ++attempt) {
        buf.resize(bufSize);
        ULONG needed = 0;
        status = pNtQuery(5 /* SystemProcessInformation */, buf.data(), bufSize, &needed);
        if (status == 0) break;
        if (status == static_cast<LONG>(0xC0000004L) /* STATUS_INFO_LENGTH_MISMATCH */) {
            bufSize = std::max(bufSize * 2, needed + 65536);
            continue;
        }
        return ProcessActivityState::Unknown;
    }
    if (status != 0) return ProcessActivityState::Unknown;

    size_t offset = 0;
    while (offset + sizeof(nt::SystemProcessInfo) <= buf.size()) {
        const auto* spi = reinterpret_cast<const nt::SystemProcessInfo*>(buf.data() + offset);
        if (reinterpret_cast<uintptr_t>(spi->UniqueProcessId) == static_cast<uintptr_t>(pid)) {
            if (spi->NumberOfThreads == 0) {
                return ProcessActivityState::AllSuspended;
            }
            size_t threadsOffset = offset + sizeof(nt::SystemProcessInfo);
            size_t neededThreadBytes = static_cast<size_t>(spi->NumberOfThreads) * sizeof(nt::SystemThreadInfo);
            if (threadsOffset + neededThreadBytes > buf.size()) {
                return ProcessActivityState::Unknown;
            }
            const auto* threads = reinterpret_cast<const nt::SystemThreadInfo*>(buf.data() + threadsOffset);
            for (ULONG t = 0; t < spi->NumberOfThreads; ++t) {
                const bool suspended = (threads[t].ThreadState == 5 &&
                    (threads[t].WaitReason == 5 || threads[t].WaitReason == 37));
                if (!suspended) {
                    return ProcessActivityState::Active;
                }
            }
            return ProcessActivityState::AllSuspended;
        }
        if (spi->NextEntryOffset == 0) break;
        offset += spi->NextEntryOffset;
    }
    return ProcessActivityState::NotFound;
}

inline bool FilesByteEqual(const wchar_t* pathA, const wchar_t* pathB)
{
    HANDLE hA = CreateFileW(pathA, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hA == INVALID_HANDLE_VALUE) return false;
    HANDLE hB = CreateFileW(pathB, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hB == INVALID_HANDLE_VALUE) {
        CloseHandle(hA);
        return false;
    }

    LARGE_INTEGER sA{}, sB{};
    bool same = GetFileSizeEx(hA, &sA) && GetFileSizeEx(hB, &sB) && (sA.QuadPart == sB.QuadPart);
    if (same) {
        std::vector<BYTE> bufA(65536), bufB(65536);
        DWORD rA = 0, rB = 0;
        while (ReadFile(hA, bufA.data(), static_cast<DWORD>(bufA.size()), &rA, nullptr) && rA > 0) {
            if (!ReadFile(hB, bufB.data(), rA, &rB, nullptr) || rB != rA || memcmp(bufA.data(), bufB.data(), rA) != 0) {
                same = false;
                break;
            }
        }
    }
    CloseHandle(hA);
    CloseHandle(hB);
    return same;
}

inline bool StagePayloadDll()
{
    EnsurePrysloDirectories();
    std::wstring srcDll = GetSiblingPath(kPayloadDllName);
    if (GetFileAttributesW(srcDll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return GetFileAttributesW(kPayloadStaged) != INVALID_FILE_ATTRIBUTES;
    }

    if (FilesByteEqual(srcDll.c_str(), kPayloadStaged)) {
        // Ensure ACLs are still valid even if file bytes were already identical
        GrantAppContainerAccess(kPayloadStaged, false, GENERIC_READ | GENERIC_EXECUTE);
        GrantUsersAccess(kPayloadStaged, false, GENERIC_READ | GENERIC_EXECUTE);
        return true;
    }

    for (int attempt = 0; attempt < 5; ++attempt) {
        if (CopyFileW(srcDll.c_str(), kPayloadStaged, FALSE)) {
            GrantAppContainerAccess(kPayloadStaged, false, GENERIC_READ | GENERIC_EXECUTE);
            GrantUsersAccess(kPayloadStaged, false, GENERIC_READ | GENERIC_EXECUTE);
            return true;
        }
        DWORD err = GetLastError();
        if (err == ERROR_SHARING_VIOLATION || err == ERROR_USER_MAPPED_FILE) {
            // Terminate LockApp across ALL sessions holding an outdated mapped DLL
            for (auto const& m : FindAllProcessesByName(L"LockApp.exe")) {
                HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, m.pid);
                if (hProc) {
                    TerminateProcess(hProc, 0);
                    WaitForSingleObject(hProc, 2000);
                    CloseHandle(hProc);
                }
            }
            Sleep(50);
        } else {
            return GetFileAttributesW(kPayloadStaged) != INVALID_FILE_ATTRIBUTES;
        }
    }
    return false;
}

inline bool IsModuleLoadedInProcess(DWORD pid, const wchar_t* moduleName)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return false;

    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    bool found = false;
    if (Module32FirstW(snap, &me)) {
        do {
            if (_wcsicmp(me.szModule, moduleName) == 0) {
                found = true;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

inline bool InjectDllIntoProcess(DWORD pid, const std::wstring& dllPath, DWORD* outWin32Err = nullptr, DWORD* outThreadExit = nullptr)
{
    if (outWin32Err) *outWin32Err = 0;
    if (outThreadExit) *outThreadExit = 0;

    struct PendingAlloc {
        DWORD pid;
        LPVOID mem;
        HANDLE thread;
    };
    static std::mutex s_allocMu;
    static std::vector<PendingAlloc> s_pending;

    bool alreadyInFlight = false;
    {
        std::lock_guard<std::mutex> lk(s_allocMu);
        for (auto it = s_pending.begin(); it != s_pending.end();) {
            DWORD wait = WaitForSingleObject(it->thread, 0);
            if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED) {
                HANDLE hOld = OpenProcess(PROCESS_VM_OPERATION, FALSE, it->pid);
                if (hOld) {
                    VirtualFreeEx(hOld, it->mem, 0, MEM_RELEASE);
                    CloseHandle(hOld);
                }
                CloseHandle(it->thread);
                it = s_pending.erase(it);
            } else {
                if (it->pid == pid) {
                    alreadyInFlight = true;
                }
                ++it;
            }
        }
    }

    const wchar_t* modName = dllPath.c_str();
    if (const wchar_t* slash = wcsrchr(modName, L'\\')) modName = slash + 1;

    if (alreadyInFlight) {
        // Avoid spawning duplicate LoadLibraryW remote threads while the previous one is still initializing
        return IsModuleLoadedInProcess(pid, modName);
    }

    HANDLE hProc = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
        PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
        FALSE, pid);
    if (!hProc) {
        if (outWin32Err) *outWin32Err = GetLastError();
        return false;
    }

    size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    LPVOID remoteMem = VirtualAllocEx(hProc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteMem) {
        if (outWin32Err) *outWin32Err = GetLastError();
        CloseHandle(hProc);
        return false;
    }

    if (!WriteProcessMemory(hProc, remoteMem, dllPath.c_str(), bytes, nullptr)) {
        if (outWin32Err) *outWin32Err = GetLastError();
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return false;
    }

    auto pLoadLibraryW = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
    HANDLE hThread = CreateRemoteThread(hProc, nullptr, 0, pLoadLibraryW, remoteMem, 0, nullptr);
    if (!hThread) {
        if (outWin32Err) *outWin32Err = GetLastError();
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return false;
    }

    // Allow up to 12s for AV/Defender first-load scan on newly staged binaries
    DWORD waitRes = WaitForSingleObject(hThread, 12000);
    if (waitRes == WAIT_OBJECT_0) {
        DWORD exitCode = 0;
        GetExitCodeThread(hThread, &exitCode);
        if (outThreadExit) *outThreadExit = exitCode;
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hThread);
        CloseHandle(hProc);
        return IsModuleLoadedInProcess(pid, modName);
    }

    if (outWin32Err) *outWin32Err = WAIT_TIMEOUT;
    // Timeout: keep allocation alive until thread completes, tracked for future reclamation
    {
        std::lock_guard<std::mutex> lk(s_allocMu);
        s_pending.push_back({ pid, remoteMem, hThread });
    }
    CloseHandle(hProc);
    return false;
}

} // namespace Pryslo
