#pragma once

/* Where the proxy keeps everything it writes: logs, its certificate, settings,
   learned data. Always <system drive>\canopy-proxy (normally
   C:\canopy-proxy), wherever the exe itself is - so running the exe from
   the desktop does not fill the desktop with files.

   Older versions wrote these files next to the exe, later into
   <system drive>\growtopia-proxy. Files found in either place are copied
   over when they are missing here (never overwritten, never deleted), so
   settings carry over - never the certificate (see Certificate.cpp).

   @important (security): the folder sits in the root of the system drive,
   where every user may create and change folders by default. The proxy runs
   elevated and installs the certificate it finds here, so the folder is
   handed to Administrators on every start: owner Administrators, protected
   ACL, full control for Administrators and SYSTEM, read-only for users (so
   proxy.log can still be opened). */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include <filesystem>
#include <string>
#include <system_error>

inline void SecureDataFolder(const std::filesystem::path& dir) {
    /* taking the folder over from another owner needs this privilege */
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        if (LookupPrivilegeValueW(nullptr, L"SeTakeOwnershipPrivilege", &tp.Privileges[0].Luid))
            AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr);
        CloseHandle(token);
    }
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)", SDDL_REVISION_1, &sd, nullptr)) return;
    BOOL present = FALSE, defaulted = FALSE, ownerDefaulted = FALSE;
    PACL dacl = nullptr;
    PSID owner = nullptr;
    if (GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && GetSecurityDescriptorOwner(sd, &owner, &ownerDefaulted)) {
        std::wstring wide = dir.wstring();
        /* also hands the new inherited rules down to the files inside */
        SetNamedSecurityInfoW(wide.data(), SE_FILE_OBJECT,
            OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
            owner, nullptr, dacl, nullptr);
    }
    LocalFree(sd);
}

inline const std::filesystem::path& DataDir() {
    static const std::filesystem::path dir = [] {
        wchar_t drive[MAX_PATH]{};
        const DWORD n = GetEnvironmentVariableW(L"SystemDrive", drive, MAX_PATH);
        const std::wstring root = (n > 0 && n < MAX_PATH) ? std::wstring(drive, n) : std::wstring(L"C:");
        std::filesystem::path d = std::filesystem::path(root + L"\\") / L"canopy-proxy";

        std::error_code ec;
        std::filesystem::create_directories(d, ec);
        if (ec) return std::filesystem::path(L".");  /* last resort: current folder */
        SecureDataFolder(d);

        /* the data folder of the versions before the rename */
        const std::filesystem::path old = std::filesystem::path(root + L"\\") / L"growtopia-proxy";
        if (std::filesystem::is_directory(old, ec)) {
            for (const auto& e : std::filesystem::directory_iterator(old, ec)) {
                if (!e.is_regular_file(ec) || e.path().extension() == L".pem") continue;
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
