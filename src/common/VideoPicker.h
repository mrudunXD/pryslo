#pragma once

#include "JsonConfig.h"
#include <windows.h>
#include <algorithm>
#include <random>
#include <string>
#include <vector>

namespace Pryslo {

inline bool IsSupportedVideoExtension(const std::wstring& name)
{
    size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = name.substr(dot);
    for (auto& ch : ext) ch = static_cast<wchar_t>(towlower(ch));
    return ext == L".mp4" || ext == L".mkv" || ext == L".mov" || ext == L".webm" || ext == L".wmv";
}

inline const wchar_t* GetMimeTypeForVideo(const std::wstring& name)
{
    size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) return L"video/mp4";
    std::wstring ext = name.substr(dot);
    for (auto& ch : ext) ch = static_cast<wchar_t>(towlower(ch));
    if (ext == L".webm") return L"video/webm";
    if (ext == L".mkv")  return L"video/x-matroska";
    if (ext == L".mov")  return L"video/quicktime";
    if (ext == L".wmv")  return L"video/x-ms-wmv";
    return L"video/mp4";
}

inline std::vector<std::wstring> EnumerateFolderVideos(const std::wstring& folderPath)
{
    std::vector<std::wstring> items;
    if (folderPath.empty()) return items;

    std::wstring pattern = folderPath;
    if (pattern.back() != L'\\' && pattern.back() != L'/') pattern += L'\\';
    std::wstring dirPrefix = pattern;
    pattern += L"*.*";

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return items;

    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            if (IsSupportedVideoExtension(fd.cFileName)) {
                items.push_back(dirPrefix + fd.cFileName);
            }
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);

    std::sort(items.begin(), items.end());
    return items;
}

inline std::wstring PickPlaylistVideo(const SurfaceSettings& surf, size_t& inOutIndex, bool advance = true)
{
    if (surf.sourceMode == L"folder" && !surf.folderPath.empty()) {
        auto files = EnumerateFolderVideos(surf.folderPath);
        if (!files.empty()) {
            if (!advance) {
                return files[inOutIndex % files.size()];
            }
            if (surf.playlistOrder == L"shuffle") {
                static std::mt19937 rng{ static_cast<unsigned>(GetTickCount64()) };
                std::uniform_int_distribution<size_t> dist(0, files.size() - 1);
                inOutIndex = dist(rng);
            } else if (surf.playlistOrder == L"sequential") {
                inOutIndex = (inOutIndex + 1) % files.size();
            } else {
                inOutIndex = 0;
            }
            return files[inOutIndex];
        }
    }
    return surf.videoPath;
}

} // namespace Pryslo
