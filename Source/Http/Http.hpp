#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "HTTP/Http_Extension.h"

/* @important: this header used to embed a self-signed certificate AND its
 * private key as a raw string literal, and the class installed that shared
 * certificate into the Windows ROOT store. Anybody with the repository could
 * therefore impersonate HTTPS traffic on every machine that ran the proxy.
 *
 * The embedded material is gone. Certificate::Ensure() (Certificate.hpp)
 * generates per-machine material on first run, and the certificate is trusted
 * only between InitializeCertificate() and Cleanup().
 */
class HttpManager {
public:
    /* @param requestBody the body the game client sent to server_data.php.
       Empty means "no client request yet" -> the values from Config.hpp are used
       for a startup probe. Forwarding the client's own body is what keeps the
       proxy working when Growtopia bumps version/protocol (5.61/225 -> 5.62/228)
       or adds fields such as fhash/cbits. */
    bool Fetcher(const std::string& requestBody = std::string());
    void Injector();

    /* Removes the machine-local certificate from the Windows ROOT store and
       drops the managed block from the hosts file. Idempotent, and safe to
       call when nothing was installed (crash-recovery path). */
    void Cleanup();

    /* Undoes what a killed or crashed proxy left behind (watchdog process). */
    static void CleanupAfterCrash();

public:
    bool fetching = false;
    std::atomic<bool> listening{ false };
    std::string server_data_cache;
    std::chrono::steady_clock::time_point cached_at{};  /* guarded by cache_mutex */
    std::string cached_request;  /* the exact body server_data_cache answers, guarded by cache_mutex */
    std::mutex cache_mutex;
    std::string official_ip;

    std::string certificate_path;
    std::string certificate_key_path;
    std::string root_thumbprint;

private:
    bool InitializeCertificate();

    static auto getValue(const std::string& src, const std::string& key) -> std::string {
        const std::string search = key + "|";
        size_t pos = src.find(search);
        if (pos == std::string::npos) return "";

        pos += search.length();
        size_t end = src.find("\n", pos);
        if (end == std::string::npos) end = src.length();

        return src.substr(pos, end - pos);
    }

private:
    std::atomic<bool> certificate_installed{ false };
    /* one lock for "install" and "undo": closing the window while the proxy is
       still starting must not leave something installed after the cleanup */
    std::mutex system_mutex;
    bool cleanup_done = false;  /* guarded by system_mutex */
};

extern HttpManager Http;
