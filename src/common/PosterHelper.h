#pragma once

namespace Pryslo {

bool ExtractVideoPosterFrame(const wchar_t* videoPath, const wchar_t* outJpegPath);
bool SetSystemLockScreenPoster(const wchar_t* jpegPath);
bool SetSystemDesktopPoster(const wchar_t* jpegPath);

} // namespace Pryslo
