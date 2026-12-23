#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace System {
	bool RelaunchAsAdmin();
	bool IsTrueAdmin();
	bool EnableDebugPrivilege();

	/* --- hosts file ---------------------------------------------------------
	   @important: the upstream implementation opened the hosts file with
	   std::ios::trunc and wrote Microsoft's sample content back, so every entry
	   the user had (license servers, telemetry blockers, other dev tools) was
	   destroyed permanently and never restored. The functions below only ever
	   add, replace or remove one clearly delimited block. */
	std::string hostsFilePath();
	bool hostsBlockPresent();
	bool installHostsBlock(const std::string& ipAddress);
	bool removeHostsBlock();

	void flushDns();
	std::string resolveHostA(const std::string& hostname);
	int findProcess(const std::wstring& program);

	/* Folders that may hold the Growtopia install, best first: the folder of
	   the running Growtopia.exe, %LOCALAPPDATA%\Growtopia, and the same path
	   as the ANSI API spells it. @important: the official installer uses the
	   ANSI path, so on an account like "ağaç" the game lands in
	   C:\Users\agaç\... (best-fit ğ->g) - a different folder than the
	   real profile. Only existing folders are returned. */
	std::vector<std::filesystem::path> growtopiaDirs();
	std::filesystem::path growtopiaExe();  /* empty if not installed */
	void endProcess(const std::wstring& program);
	void startProcess(const std::wstring& program);
	bool startProcessChecked(const std::wstring& program);

	/* --- Windows certificate store -----------------------------------------
	   The proxy installs its per-machine certificate into ROOT only while it
	   runs; these exist so the shutdown path can undo exactly that one entry
	   (identified by its SHA-1 thumbprint) instead of leaving trust behind. */
	bool isCertInRootStore(const std::string& thumbprint);
	bool installRootCert(const std::string& certPath);
	bool removeRootCert(const std::string& thumbprint);
}

namespace Packet {
	bool Contains(const std::string& packet, const std::string& key);

	template <typename T>
	bool ContainsValue(const std::string& packet, const std::string& key);

    template <typename T>
	T ExtractValue(const std::string& packet, const std::string& key, T defaultValue);

	template<typename T>
	T ExtractCustom(const std::string& data, const std::string& starter, size_t startIndex, const std::string& delimiter);

	bool Change(std::string& data, const std::string& starter, size_t startIndex, const std::string& delimiter, const std::string& newValue);
}