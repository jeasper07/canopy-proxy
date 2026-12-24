#include "../Main/DataDir.hpp"
#include "Http.hpp"
#include "Certificate.hpp"
#include "../Logger/Logger.hpp"
#include "../Main/Config.hpp"
#include "../Functions/Functions.hpp"
#include "../Network/Network.hpp"

#include <exception>
#include <stdexcept>
#include <thread>
#include <chrono>

HttpManager Http;

static void replace_field(std::string& src, const std::string& key, const std::string& value) {
    const std::string prefix = key + "|";
    size_t pos = 0;
    while (pos < src.size()) {
        size_t line_end = src.find('\n', pos);
        if (line_end == std::string::npos) line_end = src.size();
        if (src.compare(pos, prefix.size(), prefix) == 0) {
            src.replace(pos, line_end - pos, prefix + value);
            return;
        }
        pos = (line_end == src.size()) ? src.size() : line_end + 1;
    }
}

namespace {

std::string DefaultServerDataBody() {
    return "version=" + Client.VERSION + "&protocol=" + Client.PROTOCOL + "&platform=" + Client.PLATFORM;
}

}  // namespace

bool HttpManager::Fetcher(const std::string& requestBody) {
    FastLog::Logger::set_thread_name("HTTP");

    /* @important: some networks (eduroam) reset TLS to www.growtopia2.com
       while www.growtopia1.com works, so both hosts are tried, each with its
       own address. The one that answered is tried first next time. */
    static const char* kHosts[] = { "www.growtopia2.com", "www.growtopia1.com" };
    static int preferred = 0;

    httplib::Headers headers = {
        { "User-Agent", "UbiServices_SDK_2022.Release.9_PC64_ansi_static" },
        { "Accept", "*/*" }
    };

    /* @important: forward the body the game client sent. The upstream code threw
       it away and always sent the hard-coded values from Config.hpp, so the proxy
       silently kept asking for protocol 225 after Growtopia shipped 228. Anything
       the current client adds (fhash, cbits, extra platform fields) now reaches
       the real server untouched. The config values are only the fallback for the
       startup probe, where no client request exists yet. */
    const std::string body = requestBody.empty() ? DefaultServerDataBody() : requestBody;
    LOG_DEBUG("server_data.php request body: [{}]", body);

    httplib::Result res;
    std::string usedHost;
    for (int k = 0; k < 2 && !res; ++k) {
        const int idx = (preferred + k) % 2;
        const std::string host = kHosts[idx];
        const std::string ip = System::resolveHostA(host);
        if (ip.empty()) { LOG_WARN("Could not resolve {}", host); continue; }

        httplib::Client cli("https://" + host);
        cli.enable_server_certificate_verification(false);
        cli.set_hostname_addr_map({ { host, ip } });
        cli.set_connection_timeout(8, 0);
        cli.set_read_timeout(10, 0);
        cli.set_write_timeout(10, 0);

        for (int attempt = 0; attempt < 2; ++attempt) {
            res = cli.Post("/growtopia/server_data.php", headers, body, "application/x-www-form-urlencoded");
            if (res) break;
            LOG_WARN("server_data.php via {} ({}) failed: {}", host, ip, httplib::to_string(res.error()));
            if (attempt == 0) std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        if (res) { preferred = idx; usedHost = host; official_ip = ip; }
    }
    if (!res) {
        LOG_ERROR("Failed to fetch server data from www.growtopia2.com and www.growtopia1.com. "
                  "Your network may block Growtopia (school/eduroam Wi-Fi often does).");
        return false;
    }
    LOG_INFO("server_data.php answered by {} ({})", usedHost, official_ip);

    if (res->status != 200 || res->body.find("server|") == std::string::npos) {
        LOG_ERROR("Unexpected server_data response (status {}): {}", res->status, res->body.substr(0, 200));
        return false;
    }

    std::string server = getValue(res->body, "server");
    std::string port = getValue(res->body, "port");
    std::string loginurl = getValue(res->body, "loginurl");
    std::string meta = getValue(res->body, "meta");

    if (server.empty() || port.empty()) {
        LOG_ERROR("server_data.php missing server/port");
        LOG_DEBUG("body: {}", res->body);
        return false;
    }
    if (loginurl.empty()) loginurl = "login.growtopiagame.com";

    LOG_DEBUG("Fetching www.growtopia2.com...");
    LOG_DEBUG("server: {}", server);
    LOG_DEBUG("port: {}", port);
    LOG_DEBUG("loginurl: {}", loginurl);
    LOG_DEBUG("meta: {}", meta);

    Server.IP = server;
    try {
        const int parsedPort = std::stoi(port);
        if (parsedPort <= 0 || parsedPort > 65535) throw std::out_of_range("port out of range");
        Server.UDP = static_cast<uint16_t>(parsedPort);
    }
    catch (const std::exception& e) {
        LOG_ERROR("server_data.php returned an unusable port [{}]: {}", port, e.what());
        return false;
    }

    {
        ENetAddress check{};
        check.type = ENET_ADDRESS_TYPE_IPV4;
        if (enet_address_set_host_ip(&check, Server.IP.c_str()) != 0) {
            LOG_ERROR("Invalid server IP from server_data.php: {}", Server.IP);
            return false;
        }
    }
    /* The network thread picks it up on the next login connection. */
    Network.SetMainServer(Server.IP, Server.UDP);
    LOG_INFO("Login server: {}:{}", Server.IP, Server.UDP);

    std::string rewritten = res->body;
    replace_field(rewritten, "server", Local.IP);
    replace_field(rewritten, "port", std::to_string(Local.UDP));

    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        server_data_cache = rewritten;
        cached_request = body;
        cached_at = std::chrono::steady_clock::now();
    }

    LOG_INFO("Fetched the api from {}", usedHost);
    return true;
}

void HttpManager::Injector() {
    using namespace httplib;

    FastLog::Logger::set_thread_name("HTTP");

    if (!InitializeCertificate()) {
        LOG_ERROR("HTTPS interception could not be prepared; the game will fail to log in.");
        LOG_USER_ERROR("Could not install the proxy certificate. Close the proxy and run it again as administrator.");
        return;
    }

    /* Startup probe only. The authoritative request is the one the game client
       sends later (see the POST handler), so a failure here must not take the
       proxy down before the client has had a chance to ask. */
    if (!Fetcher()) {
        LOG_WARN("Startup probe for server_data.php failed; waiting for the game client to send its own request");
    }

    SSLServer svr(certificate_path.c_str(), certificate_key_path.c_str());
    if (!svr.is_valid()) {
        LOG_ERROR("Invalid SSL configuration!");
        return;
    }

    svr.new_task_queue = [] { return new httplib::ThreadPool(8); };

    svr.Get("/", [&](const Request& req, Response& res) {
        res.set_content("Simple C++ HTTP Server\nOptimized Version", "text/plain");
    });

    svr.Post("/growtopia/server_data.php", [&](const Request& req, Response& res) {
        FastLog::Logger::set_thread_name("HTTP");
        LOG_WARN("Request: /growtopia/server_data.php (body: [{}])", req.body);

        std::string cache;
        bool cache_matches = false;
        {
            std::lock_guard<std::mutex> lock(cache_mutex);
            cache = server_data_cache;
            /* Re-ask the real server every 5 minutes: the login server can move. */
            cache_matches = !cache.empty() && cached_request == req.body &&
                            std::chrono::steady_clock::now() - cached_at < std::chrono::minutes(5);
        }

        if (!cache_matches) {
            fetching = true;
            const bool ok = Fetcher(req.body);
            fetching = false;
            std::lock_guard<std::mutex> lock(cache_mutex);
            cache = server_data_cache;
            if (!ok || cache.empty()) {
                LOG_USER_ERROR("Could not reach the Growtopia servers. Check your internet connection; the game will retry.");
                res.status = 500;
                res.set_content("Internal Server Error: No server data available.", "text/plain");
                return;
            }
        }

        res.set_content(cache, "text/plain");
    });

    if (!svr.bind_to_port(Local.IP, Local.TCP)) {
        LOG_ERROR("Failed to bind to port {}! Close anything using HTTPS (IIS, other proxies) and retry.", Local.TCP);
        LOG_USER_ERROR("Port {} is used by another program (another proxy, IIS, ...). Close it and restart the proxy.", Local.TCP);
        return;
    }

    bool redirected = false;
    {
        std::lock_guard<std::mutex> lock(system_mutex);
        if (cleanup_done) return;  /* already closing */
        redirected = System::installHostsBlock(Local.IP);
    }
    if (!redirected) {
        LOG_ERROR("Could not redirect the Growtopia hosts entries; the game would keep talking to the real server.");
        LOG_USER_ERROR("Could not redirect Growtopia to the proxy (hosts file). An antivirus may be blocking it.");
        return;
    }

    listening = true;
    LOG_INFO("Started HTTP server on {}:{}", Local.IP, Local.TCP);

    if (!svr.listen_after_bind()) {
        LOG_ERROR("HTTP server listen failed on port {}!", Local.TCP);
    }
}

bool HttpManager::InitializeCertificate() {
    /* A previous run that crashed or was killed may have left the managed hosts
       block and a trusted certificate behind. Start from a clean slate so the
       invariant "trusted only while running" holds across restarts. */
    System::removeHostsBlock();

    /* in the data folder (DataDir.hpp): with "." it depended on the folder
       the proxy was started from */
    const Certificate::Material material = Certificate::Ensure(
        DataDir().string(),
        { "growtopia1.com", "www.growtopia1.com", "growtopia2.com", "www.growtopia2.com" });

    if (!material.ok) {
        LOG_ERROR("Certificate preparation failed: {}", material.error);
        return false;
    }

    certificate_path = material.cert_path;
    certificate_key_path = material.key_path;
    root_thumbprint = material.thumbprint;

    LOG_INFO("Using machine-local certificate [{}]", root_thumbprint);

    std::lock_guard<std::mutex> lock(system_mutex);
    if (cleanup_done) return false;  /* already closing */

    /* Idempotent: drop a stale entry first so regenerated certificates never
       accumulate duplicates in the ROOT store. */
    if (System::isCertInRootStore(root_thumbprint)) {
        System::removeRootCert(root_thumbprint);
    }

    if (!System::installRootCert(certificate_path)) {
        return false;
    }

    certificate_installed = true;
    return true;
}

void HttpManager::Cleanup() {
    /* a second caller waits here until the first one is done */
    std::lock_guard<std::mutex> lock(system_mutex);
    if (cleanup_done) return;
    cleanup_done = true;

    /* hosts first: Windows allows only a few seconds while closing, and a
       leftover block keeps the game from connecting without the proxy */
    System::removeHostsBlock();

    if (certificate_installed.exchange(false)) {
        System::removeRootCert(root_thumbprint);
    }
}

void HttpManager::CleanupAfterCrash() {
    System::removeHostsBlock();
    const std::string thumbprint = Certificate::ThumbprintOf((DataDir() / L"growtopia.pem").string());
    if (!thumbprint.empty()) System::removeRootCert(thumbprint);
}
