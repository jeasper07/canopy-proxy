#pragma once

/* Where the proxy keeps everything it writes: logs, its certificate, settings,
   learned data. Always <system drive>\canopy-proxy (normally
   C:\canopy-proxy), wherever the exe itself is - so running the exe from
   the desktop does not fill the desktop with files.

   Older versions wrote these files next to the exe, later into
   <system drive>\growtopia-proxy. Files found in either place are copied
   over when they are missing here (never overwritten, never deleted), so
   settings and the certificate carry over. */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <filesystem>
#include <string>
#include <system_error>

inline const std::filesystem::path& DataDir() {
    static const std::filesystem::path dir = [] {
        wchar_t drive[MAX_PATH]{};
        const DWORD n = GetEnvironmentVariableW(L"SystemDrive", drive, MAX_PATH);
        const std::wstring root = (n > 0 && n < MAX_PATH) ? std::wstring(drive, n) : std::wstring(L"C:");
        std::filesystem::path d = std::filesystem::path(root + L"\\") / L"canopy-proxy";

        std::error_code ec;
        std::filesystem::create_directories(d, ec);
        if (ec) return std::filesystem::path(L".");  /* last resort: current folder */

        /* the data folder of the versions before the rename */
        const std::filesystem::path old = std::filesystem::path(root + L"\\") / L"growtopia-proxy";
        if (std::filesystem::is_directory(old, ec)) {
            for (const auto& e : std::filesystem::directory_iterator(old, ec)) {
                if (!e.is_regular_file(ec)) continue;
                const auto to = d / e.path().filename();
                if (!std::filesystem::exists(to, ec)) std::filesystem::copy_file(e.path(), to, ec);
            }
        }

        wchar_t self[MAX_PATH * 2];
        const DWORD len = GetModuleFileNameW(nullptr, self, MAX_PATH * 2);
        if (len > 0 && len < MAX_PATH * 2) {
            const std::filesystem::path exeDir = std::filesystem::path(std::wstring(self, len)).parent_path();
            if (!std::filesystem::equivalent(exeDir, d, ec)) {
                static const wchar_t* carried[] = {
                    L"growtopia.pem", L"growtopia.key.pem",
                    L"vends.txt", L"outfits.txt", L"warp_off.txt",
                    L"visual_name.txt", L"punch_effects.txt", L"items.dat",
                };
                for (const wchar_t* f : carried) {
                    const auto from = exeDir / f, to = d / f;
                    if (std::filesystem::exists(from, ec) && !std::filesystem::exists(to, ec))
                        std::filesystem::copy_file(from, to, ec);
                }
            }
        }
        return d;
    }();
    return dir;
}

inline std::filesystem::path DataFile(const wchar_t* name) { return DataDir() / name; }
