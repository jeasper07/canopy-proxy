#pragma once
#include "Functions.hpp"
#include "../Logger/Logger.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <windns.h>
#include <wincrypt.h>
#pragma comment(lib, "Dnsapi.lib")
#pragma comment(lib, "Crypt32.lib")
#endif

#include <string>
#include <fstream>
#include <cstdio>
#include <sstream>
#include <filesystem>
#include <system_error>


bool System::RelaunchAsAdmin() {
    wchar_t szPath[MAX_PATH];
    if (!GetModuleFileNameW(NULL, szPath, MAX_PATH)) return false;

    SHELLEXECUTEINFOW sei = { sizeof(sei) };
    sei.lpVerb = L"runas";
    sei.lpFile = szPath;
    sei.hwnd = NULL;
    sei.nShow = SW_SHOWNORMAL;

    if (!ShellExecuteExW(&sei)) {
        DWORD dwErr = GetLastError();
        if (dwErr == ERROR_CANCELLED) return false;
    }

    ExitProcess(0);
    return true;
}

bool System::IsTrueAdmin() {
    BOOL fIsRunAsAdmin = FALSE;
    PSID pAdministratorsGroup = NULL;

    SID_IDENTIFIER_AUTHORITY NtAuthority = SECURITY_NT_AUTHORITY;
    if (AllocateAndInitializeSid(
        &NtAuthority, 2,
        SECURITY_BUILTIN_DOMAIN_RID,
        DOMAIN_ALIAS_RID_ADMINS,
        0, 0, 0, 0, 0, 0,
        &pAdministratorsGroup))
    {
        CheckTokenMembership(NULL, pAdministratorsGroup, &fIsRunAsAdmin);
        FreeSid(pAdministratorsGroup);
    }

    return fIsRunAsAdmin;
}

bool System::EnableDebugPrivilege() {
    HANDLE hToken;
    TOKEN_PRIVILEGES tp;
    LUID luid;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken)) return false;
    if (!LookupPrivilegeValue(NULL, SE_DEBUG_NAME, &luid)) return false;

    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

    AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), NULL, NULL);
    CloseHandle(hToken);

    return GetLastError() == ERROR_SUCCESS;
}

namespace {

constexpr const char* kHostsBlockBegin = "# >>> GrowtopiaProxy managed block (do not edit) >>>";
constexpr const char* kHostsBlockEnd = "# <<< GrowtopiaProxy managed block <<<";

const char* const kProxiedHosts[] = {
    "growtopia1.com",
    "www.growtopia1.com",
    "growtopia2.com",
    "www.growtopia2.com",
};

std::wstring ToWide(const std::string& text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0) return {};
    std::wstring wide(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), wide.data(), size);
    return wide;
}

bool ReadWholeFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

/* Written through a temp file + MoveFileExW: hosts is consulted by every name
   resolution on the machine, so a crash mid-write must never leave it
   truncated. The upstream code wrote it straight with std::ios::trunc. */
bool WriteWholeFileAtomic(const std::string& path, const std::string& content) {
    const std::string tempPath = path + ".growtopiaproxy.tmp";

    {
        std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out.good()) return false;
    }

    const std::wstring wideTemp = ToWide(tempPath);
    const std::wstring widePath = ToWide(path);
    const BOOL moved = MoveFileExW(wideTemp.c_str(), widePath.c_str(),
                                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!moved) {
        DeleteFileW(wideTemp.c_str());
        return false;
    }
    return true;
}

/* Removes every managed block. A block that lost its closing marker (the user
   or another program edited the file) must not redirect the game forever, so
   there only our own lines directly after the opening marker are dropped. */
std::string StripHostsBlock(const std::string& content) {
    std::string result;
    bool inside = false;
    for (size_t pos = 0; pos < content.size();) {
        size_t end = content.find('\n', pos);
        end = (end == std::string::npos) ? content.size() : end + 1;
        const std::string line = content.substr(pos, end - pos);
        pos = end;

        if (line.find(kHostsBlockBegin) != std::string::npos) { inside = true; continue; }
        if (line.find(kHostsBlockEnd) != std::string::npos) { inside = false; continue; }
        if (inside) {
            bool ours = false;
            for (const char* host : kProxiedHosts) ours = ours || line.find(host) != std::string::npos;
            if (ours) continue;
            inside = false;
        }
        result += line;
    }
    return result;
}

/* The clean hosts file Windows puts back at the next boot when the PC lost
   power (or froze) while the proxy was running. */
std::string BootRestorePath() { return System::hostsFilePath() + ".growtopiaproxy.restore"; }

bool BootRestoreRegistered(const std::wstring& staged) {
    std::vector<wchar_t> data(1 << 16);
    DWORD size = 0;
    LSTATUS status;
    do {
        size = static_cast<DWORD>(data.size() * sizeof(wchar_t));
        status = RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager",
                              L"PendingFileRenameOperations", RRF_RT_REG_MULTI_SZ, nullptr, data.data(), &size);
        if (status == ERROR_MORE_DATA) data.resize(data.size() * 2);
    } while (status == ERROR_MORE_DATA && data.size() < (1u << 24));
    if (status != ERROR_SUCCESS) return false;
    return std::wstring(data.data(), size / sizeof(wchar_t)).find(staged) != std::wstring::npos;
}

/* @important: nothing of ours runs when the power goes, so Windows itself is
   asked for the repair: a rename that is carried out during the next boot.
   Deleting the staged file cancels it (Windows skips a missing source), which
   is what a normal exit does. */
void ArmBootRestore(const std::string& cleanContent) {
    const std::string staged = BootRestorePath();
    if (!WriteWholeFileAtomic(staged, cleanContent)) {
        LOG_WARN("Could not stage the clean hosts file for the next boot");
        return;
    }
    const std::wstring wide = ToWide(staged);
    if (BootRestoreRegistered(wide)) return;  /* still there from an earlier run */
    if (!MoveFileExW(wide.c_str(), ToWide(System::hostsFilePath()).c_str(),
                     MOVEFILE_DELAY_UNTIL_REBOOT | MOVEFILE_REPLACE_EXISTING))
        LOG_WARN("Could not schedule the hosts repair for the next boot (Win32 error {})", GetLastError());
}

void DisarmBootRestore() { DeleteFileW(ToWide(BootRestorePath()).c_str()); }

}  // namespace

std::string System::hostsFilePath() {
    return "C:\\Windows\\System32\\drivers\\etc\\hosts";
}

bool System::hostsBlockPresent() {
    std::string content;
    if (!ReadWholeFile(hostsFilePath(), content)) return false;
    return content.find(kHostsBlockBegin) != std::string::npos;
}

bool System::installHostsBlock(const std::string& ipAddress) {
    namespace fs = std::filesystem;

    const std::string path = hostsFilePath();
    std::string content;
    if (!ReadWholeFile(path, content)) {
        LOG_ERROR("Could not read the hosts file at {}", path);
        return false;
    }

    /* One-time backup of the user's original file; never overwritten, so it is
       still there if a later block removal goes wrong. */
    const std::string backup = path + ".growtopiaproxy.bak";
    std::error_code ec;
    if (!fs::exists(backup, ec)) {
        fs::copy_file(path, backup, ec);
        if (ec) LOG_WARN("Could not back up the hosts file ({})", ec.message());
        else LOG_INFO("Original hosts file backed up to {}", backup);
    }

    std::string base = StripHostsBlock(content);
    if (!base.empty() && base.back() != '\n') base.push_back('\n');

    ArmBootRestore(base);

    std::string block = std::string(kHostsBlockBegin) + "\n";
    for (const char* host : kProxiedHosts) {
        block += ipAddress + " " + host + "\n";
    }
    block += std::string(kHostsBlockEnd) + "\n";

    if (!WriteWholeFileAtomic(path, base + block)) {
        LOG_ERROR("Could not write the hosts file at {}", path);
        return false;
    }

    flushDns();
    LOG_INFO("Redirected the Growtopia HTTP hosts to {} (managed block)", ipAddress);
    return true;
}

bool System::removeHostsBlock() {
    const std::string path = hostsFilePath();
    std::string content;
    if (!ReadWholeFile(path, content)) return false;
    if (content.find(kHostsBlockBegin) == std::string::npos) {
        DisarmBootRestore();
        return true;
    }

    if (!WriteWholeFileAtomic(path, StripHostsBlock(content))) {
        LOG_ERROR("Could not restore the hosts file at {}", path);
        return false;
    }

    DisarmBootRestore();  /* only now: until here the boot repair is still needed */
    flushDns();
    LOG_INFO("Removed the GrowtopiaProxy block from the hosts file");
    return true;
}

void System::flushDns() {
    using DnsFlushFn = BOOL(WINAPI*)();
    HMODULE dnsapi = GetModuleHandleW(L"dnsapi.dll");
    if (!dnsapi) dnsapi = LoadLibraryW(L"dnsapi.dll");
    if (!dnsapi) return;
    auto fn = reinterpret_cast<DnsFlushFn>(GetProcAddress(dnsapi, "DnsFlushResolverCache"));
    if (fn) fn();
}

std::string System::resolveHostA(const std::string& hostname) {
    PDNS_RECORD records = nullptr;
    const DWORD flags = DNS_QUERY_BYPASS_CACHE | DNS_QUERY_NO_HOSTS_FILE | DNS_QUERY_WIRE_ONLY;
    DNS_STATUS status = DnsQuery_A(hostname.c_str(), DNS_TYPE_A, flags, nullptr, &records, nullptr);
    if (status != 0 || !records) {
        LOG_ERROR("DNS query failed for {} (status {})", hostname, static_cast<int>(status));
        return {};
    }

    std::string ip;
    for (PDNS_RECORD p = records; p; p = p->pNext) {
        if (p->wType != DNS_TYPE_A) continue;
        const unsigned long addr = p->Data.A.IpAddress;
        char buf[16]{};
        std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
            static_cast<unsigned>(addr & 0xFFu),
            static_cast<unsigned>((addr >> 8) & 0xFFu),
            static_cast<unsigned>((addr >> 16) & 0xFFu),
            static_cast<unsigned>((addr >> 24) & 0xFFu));
        ip = buf;
        break;
    }

    DnsRecordListFree(records, DnsFreeRecordList);
    return ip;
}

int System::findProcess(const std::wstring& program) {
    PROCESSENTRY32W entry;
    entry.dwSize = sizeof(PROCESSENTRY32W);

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return -1;

    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, program.c_str()) == 0) {
                CloseHandle(snapshot);
                return static_cast<int>(entry.th32ProcessID);
            }
        } while (Process32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return -1;
}

std::vector<std::filesystem::path> System::growtopiaDirs() {
    std::vector<std::filesystem::path> out;
    auto add = [&](const std::filesystem::path& dir) {
        std::error_code ec;
        if (dir.empty() || !std::filesystem::is_directory(dir, ec)) return;
        for (const auto& known : out) if (std::filesystem::equivalent(known, dir, ec)) return;
        out.push_back(dir);
    };

    /* 1. The running game knows where it lives. */
    const int pid = findProcess(L"Growtopia.exe");
    if (pid > 0) {
        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid))) {
            wchar_t buf[MAX_PATH * 2];
            DWORD len = static_cast<DWORD>(std::size(buf));
            if (QueryFullProcessImageNameW(h, 0, buf, &len)) add(std::filesystem::path(std::wstring(buf, len)).parent_path());
            CloseHandle(h);
        }
    }

    /* 2. The real (Unicode) local app data folder. */
    if (const wchar_t* lad = _wgetenv(L"LOCALAPPDATA")) add(std::filesystem::path(lad) / L"Growtopia");

    /* 3. The same folder as an ANSI program sees it. */
    char ansi[MAX_PATH * 2];
    const DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", ansi, static_cast<DWORD>(sizeof(ansi)));
    if (n > 0 && n < sizeof(ansi)) {
        wchar_t wide[MAX_PATH * 2];
        const int w = MultiByteToWideChar(CP_ACP, 0, ansi, static_cast<int>(n), wide, static_cast<int>(std::size(wide)));
        if (w > 0) add(std::filesystem::path(std::wstring(wide, w)) / L"Growtopia");
    }

    return out;
}

std::filesystem::path System::growtopiaExe() {
    std::error_code ec;
    for (const auto& dir : growtopiaDirs()) {
        const auto exe = dir / L"Growtopia.exe";
        if (std::filesystem::is_regular_file(exe, ec)) return exe;
    }
    return {};
}

void System::endProcess(const std::wstring& program) {
    PROCESSENTRY32W entry;
    entry.dwSize = sizeof(PROCESSENTRY32W);

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;

    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, program.c_str()) == 0) {
                HANDLE hProcess = OpenProcess(PROCESS_ALL_ACCESS, FALSE, entry.th32ProcessID);
                if (!hProcess) continue;

                TerminateProcess(hProcess, 0);
                CloseHandle(hProcess);
            }
        } while (Process32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
}

void System::startProcess(const std::wstring& program) {
    startProcessChecked(program);
}

/* @important: the old version silently ignored a failed CreateProcessW, so a
   missing Growtopia.exe looked like "the proxy does nothing". Callers need the
   boolean to tell the user what is actually wrong. */
bool System::startProcessChecked(const std::wstring& program) {
    STARTUPINFOW si{};
    PROCESS_INFORMATION pi{};

    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));

    if (!CreateProcessW(program.c_str(), NULL, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        LOG_ERROR("Could not start the game process (Win32 error {}). "
                  "Is Growtopia installed?",
                  GetLastError());
        return false;
    }

    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
}

namespace {

bool RunHidden(const std::string& commandLine, DWORD& exitCode) {
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    std::string mutableCommand = commandLine;

    if (!CreateProcessA(nullptr, mutableCommand.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        LOG_ERROR("Could not launch: {}", commandLine);
        return false;
    }

    WaitForSingleObject(pi.hProcess, 30000);
    exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
}

/* Guards the only place where a value is concatenated into a command line. */
bool IsHexThumbprint(const std::string& thumbprint) {
    if (thumbprint.size() != 40) return false;
    for (char c : thumbprint) {
        const bool isDigit = (c >= '0' && c <= '9');
        const bool isUpper = (c >= 'A' && c <= 'F');
        const bool isLower = (c >= 'a' && c <= 'f');
        if (!isDigit && !isUpper && !isLower) return false;
    }
    return true;
}

}  // namespace

bool System::isCertInRootStore(const std::string& thumbprint) {
    if (!IsHexThumbprint(thumbprint)) return false;

    DWORD exitCode = 1;
    if (!RunHidden("certutil -store ROOT " + thumbprint, exitCode)) return false;
    return exitCode == 0;
}

bool System::installRootCert(const std::string& certPath) {
    /* The path is generated by Certificate::Ensure(), so this is defensive only. */
    if (certPath.find('"') != std::string::npos) {
        LOG_ERROR("Refusing to install a certificate path containing a quote");
        return false;
    }

    DWORD exitCode = 1;
    if (!RunHidden("certutil -addstore -f ROOT \"" + certPath + "\"", exitCode)) return false;

    if (exitCode != 0) {
        LOG_ERROR("certutil -addstore failed with code {}", exitCode);
        return false;
    }

    LOG_INFO("Certificate installed into the Windows ROOT store (removed again on exit)");
    return true;
}

/* @important: no certutil here. This also runs while Windows shuts down, when
   new processes can no longer be started. */
bool System::removeRootCert(const std::string& thumbprint) {
    if (!IsHexThumbprint(thumbprint)) return false;

    BYTE hash[20]{};
    for (size_t i = 0; i < sizeof(hash); ++i)
        hash[i] = static_cast<BYTE>(std::stoul(thumbprint.substr(i * 2, 2), nullptr, 16));
    CRYPT_HASH_BLOB blob{ sizeof(hash), hash };

    HCERTSTORE store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_LOCAL_MACHINE, L"ROOT");
    if (!store) {
        LOG_WARN("Could not open the Windows ROOT store (Win32 error {})", GetLastError());
        return false;
    }
    PCCERT_CONTEXT cert = CertFindCertificateInStore(store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0,
                                                     CERT_FIND_SHA1_HASH, &blob, nullptr);
    /* CertDeleteCertificateFromStore releases the context itself */
    const bool removed = cert && CertDeleteCertificateFromStore(cert);
    CertCloseStore(store, 0);

    if (!removed) {
        LOG_WARN("Certificate [{}] was not in the Windows ROOT store or could not be removed", thumbprint);
        return false;
    }
    LOG_INFO("Certificate [{}] removed from the Windows ROOT store", thumbprint);
    return true;
}



bool Packet::Contains(const std::string& packet, const std::string& key) {
    return packet.find(key) != std::string::npos;
}

template <typename T>
bool Packet::ContainsValue(const std::string& packet, const std::string& key) {
    size_t pos = packet.find(key + "|");
    if (pos == std::string::npos) return false;
    pos += key.size() + 1;
    size_t end = packet.find('\n', pos);
    std::string valueStr = packet.substr(pos, end - pos);
    if constexpr (std::is_same_v<T, std::string>) return !valueStr.empty();
    else if constexpr (std::is_integral_v<T>) {
        if (valueStr.empty()) return false;
        for (char c : valueStr) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        }
        return true;
    }
    else return false;
}
template bool Packet::ContainsValue<std::string>(const std::string&, const std::string&);
template bool Packet::ContainsValue<int>(const std::string&, const std::string&);
template bool Packet::ContainsValue<unsigned int>(const std::string&, const std::string&);
template bool Packet::ContainsValue<long>(const std::string&, const std::string&);
template bool Packet::ContainsValue<unsigned long>(const std::string&, const std::string&);
template bool Packet::ContainsValue<long long>(const std::string&, const std::string&);
template bool Packet::ContainsValue<unsigned long long>(const std::string&, const std::string&);
template bool Packet::ContainsValue<short>(const std::string&, const std::string&);
template bool Packet::ContainsValue<unsigned short>(const std::string&, const std::string&);
template bool Packet::ContainsValue<char>(const std::string&, const std::string&);
template bool Packet::ContainsValue<unsigned char>(const std::string&, const std::string&);


template <typename T>
T Packet::ExtractValue(const std::string& packet, const std::string& key, T defaultValue) {
    size_t pos = packet.find(key + "|");
    if (pos == std::string::npos) return defaultValue;
    pos += key.size() + 1;
    size_t end = packet.find('\n', pos);
    std::string valueStr = packet.substr(pos, end - pos);
    if (valueStr.empty()) return defaultValue;
    if constexpr (std::is_same_v<T, std::string>) return valueStr;
    else if constexpr (std::is_integral_v<T>) {
        for (char c : valueStr) {
            if (!std::isdigit(static_cast<unsigned char>(c))) return defaultValue;
        }
        return static_cast<T>(std::stoll(valueStr));
    }
    else return defaultValue;
}
template std::string Packet::ExtractValue<std::string>(const std::string&, const std::string&, std::string);
template int Packet::ExtractValue<int>(const std::string&, const std::string&, int);
template unsigned int Packet::ExtractValue<unsigned int>(const std::string&, const std::string&, unsigned int);
template long Packet::ExtractValue<long>(const std::string&, const std::string&, long);
template unsigned long Packet::ExtractValue<unsigned long>(const std::string&, const std::string&, unsigned long);
template long long Packet::ExtractValue<long long>(const std::string&, const std::string&, long long);
template unsigned long long Packet::ExtractValue<unsigned long long>(const std::string&, const std::string&, unsigned long long);
template short Packet::ExtractValue<short>(const std::string&, const std::string&, short);
template unsigned short Packet::ExtractValue<unsigned short>(const std::string&, const std::string&, unsigned short);
template char Packet::ExtractValue<char>(const std::string&, const std::string&, char);
template unsigned char Packet::ExtractValue<unsigned char>(const std::string&, const std::string&, unsigned char);

template<typename T>
T Packet::ExtractCustom(const std::string& data, const std::string& starter, size_t startIndex, const std::string& delimiter) {
    size_t start = 0;
    size_t count = 0;

    while (count < startIndex) {
        start = data.find(starter, start);
        if (start == std::string::npos) throw std::runtime_error("Not enough '" + starter + "' in string");
        start += starter.length();
        count++;
    }

    size_t end = data.find(delimiter, start);
    if (end == std::string::npos) end = data.length();
    std::string result = data.substr(start, end - start);

    if constexpr (std::is_same_v<T, std::string>) return result;
    else if constexpr (std::is_integral_v<T>) {
        try { return static_cast<T>(std::stoll(result)); }
        catch (...) { return static_cast<T>(0); }
    }
    else static_assert(!sizeof(T*), "Unsupported type");
}
template std::string Packet::ExtractCustom<std::string>(const std::string&, const std::string&, size_t, const std::string&);
template int Packet::ExtractCustom<int>(const std::string&, const std::string&, size_t, const std::string&);
template unsigned int Packet::ExtractCustom<unsigned int>(const std::string&, const std::string&, size_t, const std::string&);
template long Packet::ExtractCustom<long>(const std::string&, const std::string&, size_t, const std::string&);
template unsigned long Packet::ExtractCustom<unsigned long>(const std::string&, const std::string&, size_t, const std::string&);
template long long Packet::ExtractCustom<long long>(const std::string&, const std::string&, size_t, const std::string&);
template unsigned long long Packet::ExtractCustom<unsigned long long>(const std::string&, const std::string&, size_t, const std::string&);
template short Packet::ExtractCustom<short>(const std::string&, const std::string&, size_t, const std::string&);
template unsigned short Packet::ExtractCustom<unsigned short>(const std::string&, const std::string&, size_t, const std::string&);
template char Packet::ExtractCustom<char>(const std::string&, const std::string&, size_t, const std::string&);
template unsigned char Packet::ExtractCustom<unsigned char>(const std::string&, const std::string&, size_t, const std::string&);


bool Packet::Change(std::string& data, const std::string& starter, size_t startIndex, const std::string& delimiter, const std::string& newValue) {
    size_t start = 0;
    size_t count = 0;

    while (count < startIndex) {
        start = data.find(starter, start);
        if (start == std::string::npos) return false;
        start += starter.length();
        count++;
    }

    size_t end = data.find(delimiter, start);
    if (end == std::string::npos) end = data.length();
    data.replace(start, end - start, newValue);

    return true;
}