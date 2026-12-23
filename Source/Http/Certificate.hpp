#pragma once

#include <string>
#include <vector>

/* Machine-local certificate authority for the HTTPS interception.
 *
 * @important: Upstream GrowtopiaProxy embedded ONE self-signed certificate and
 * its private key as a string literal in Http.hpp. Every user of the project
 * therefore shared the same key, and the program installed that certificate
 * into the Windows ROOT store, so anyone with the repository could impersonate
 * any HTTPS site for every user who ever ran the proxy.
 *
 * This module replaces that with per-machine material:
 *   - generated locally with OpenSSL on first run,
 *   - never committed (see .gitignore),
 *   - installed into the ROOT store only for the lifetime of the process and
 *     removed again on exit (see HttpManager::Cleanup).
 */
namespace Certificate {

    struct Material {
        bool ok = false;
        std::string cert_path;
        std::string key_path;
        std::string thumbprint;  /* uppercase SHA-1 hex, the format certutil wants */
        std::string error;
    };

    /* Reuses a usable PEM pair inside `directory`, otherwise generates one.
       The certificate is self-signed with basicConstraints=CA:TRUE (matching
       what the Growtopia client was intercepted with before) and carries a
       SAN entry for every hostname passed in. */
    Material Ensure(const std::string& directory,
                    const std::vector<std::string>& hostnames);

    /* True when both files exist, parse, and the certificate has not expired. */
    bool IsPairUsable(const std::string& cert_path, const std::string& key_path);

    /* Uppercase hex SHA-1 of a certificate file, empty on failure. */
    std::string ThumbprintOf(const std::string& cert_path);

}  // namespace Certificate
