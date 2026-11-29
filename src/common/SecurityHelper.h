#pragma once

#include "Config.h"
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <tlhelp32.h>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Pryslo {

inline bool GrantAppContainerAccess(const wchar_t* path, bool isDirectory, DWORD accessMask = GENERIC_READ | GENERIC_EXECUTE)
{
    PSID pAppPkgSid = nullptr;
    if (!ConvertStringSidToSidW(L"S-1-15-2-1", &pAppPkgSid)) {
        return false;
    }

    PACL pOldDacl = nullptr;
    PSECURITY_DESCRIPTOR pSD = nullptr;
    DWORD err = GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &pOldDacl, nullptr, &pSD);
    if (err != ERROR_SUCCESS) {
        LocalFree(pAppPkgSid);
        return false;
    }

    EXPLICIT_ACCESS_W ea{};
    ea.grfAccessPermissions = accessMask;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = isDirectory ? SUB_CONTAINERS_AND_OBJECTS_INHERIT : NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(pAppPkgSid);

    PACL pNewDacl = nullptr;
    err = SetEntriesInAclW(1, &ea, pOldDacl, &pNewDacl);
    if (err == ERROR_SUCCESS) {
        err = SetNamedSecurityInfoW(const_cast<LPWSTR>(path), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
            nullptr, nullptr, pNewDacl, nullptr);
        LocalFree(pNewDacl);
    }

    if (pSD) LocalFree(pSD);
    LocalFree(pAppPkgSid);
    return err == ERROR_SUCCESS;
}

inline void EnsurePrysloDirectories()
{
    CreateDirectoryW(kDataDir, nullptr);
    GrantAppContainerAccess(kDataDir, true, GENERIC_READ | GENERIC_EXECUTE);

    CreateDirectoryW(kLogsDir, nullptr);
    GrantAppContainerAccess(kLogsDir, true, GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE);

    const wchar_t* logFiles[] = { kPayloadLogPath, kDesktopLogPath, kServiceLogPath };
    for (const wchar_t* lf : logFiles) {
        HANDLE h = CreateFileW(lf, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            GrantAppContainerAccess(lf, false, GENERIC_READ | GENERIC_WRITE);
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

inline DWORD FindProcessIdByName(const wchar_t* procName, DWORD* outSessionId = nullptr, DWORD targetSessionId = 0xFFFFFFFF)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, procName) == 0) {
                DWORD sid = 0;
                bool gotSid = (ProcessIdToSessionId(pe.th32ProcessID, &sid) != FALSE);
                if (targetSessionId != 0xFFFFFFFF && (!gotSid || sid != targetSessionId)) {
                    continue;
                }
                pid = pe.th32ProcessID;
                if (outSessionId) *outSessionId = sid;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

inline bool FilesByteEqual(const wchar_t* pathA, const wchar_t* pathB)
{
    HANDLE hA = CreateFileW(pathA, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hA == INVALID_HANDLE_VALUE) return false;
    HANDLE hB = CreateFileW(pathB, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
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
        return false;
    }

    if (FilesByteEqual(srcDll.c_str(), kPayloadStaged)) {
        return true;
    }

    for (int attempt = 0; attempt < 5; ++attempt) {
        if (CopyFileW(srcDll.c_str(), kPayloadStaged, FALSE)) {
            GrantAppContainerAccess(kPayloadStaged, false, GENERIC_READ | GENERIC_EXECUTE);
            return true;
        }
        DWORD err = GetLastError();
        if (err == ERROR_SHARING_VIOLATION || err == ERROR_USER_MAPPED_FILE) {
            DWORD activeSid = WTSGetActiveConsoleSessionId();
            DWORD lockPid = FindProcessIdByName(L"LockApp.exe", nullptr, activeSid);
            if (lockPid != 0) {
                HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, lockPid);
                if (hProc) {
                    TerminateProcess(hProc, 0);
                    WaitForSingleObject(hProc, 2000);
                    CloseHandle(hProc);
                }
            }
            Sleep(40);
        } else {
            return false;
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

inline bool InjectDllIntoProcess(DWORD pid, const std::wstring& dllPath)
{
    struct PendingAlloc {
        DWORD pid;
        LPVOID mem;
        HANDLE thread;
    };
    static std::mutex s_allocMu;
    static std::vector<PendingAlloc> s_pending;

    // Reclaim any remote allocations whose delayed LoadLibraryW thread has since exited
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
                ++it;
            }
        }
    }

    const wchar_t* modName = dllPath.c_str();
    if (const wchar_t* slash = wcsrchr(modName, L'\\')) modName = slash + 1;

    HANDLE hProc = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
        PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
        FALSE, pid);
    if (!hProc) return false;

    size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    LPVOID remoteMem = VirtualAllocEx(hProc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteMem) {
        CloseHandle(hProc);
        return false;
    }

    if (!WriteProcessMemory(hProc, remoteMem, dllPath.c_str(), bytes, nullptr)) {
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return false;
    }

    auto pLoadLibraryW = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
    HANDLE hThread = CreateRemoteThread(hProc, nullptr, 0, pLoadLibraryW, remoteMem, 0, nullptr);
    if (!hThread) {
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return false;
    }

    DWORD waitRes = WaitForSingleObject(hThread, 4000);
    if (waitRes == WAIT_OBJECT_0) {
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hThread);
        CloseHandle(hProc);
        return IsModuleLoadedInProcess(pid, modName);
    }

    // Timeout: keep allocation alive until thread completes, tracked for future reclamation
    {
        std::lock_guard<std::mutex> lk(s_allocMu);
        s_pending.push_back({ pid, remoteMem, hThread });
    }
    CloseHandle(hProc);
    return false;
}

} // namespace Pryslo
