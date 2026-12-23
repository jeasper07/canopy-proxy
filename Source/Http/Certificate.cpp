#include "Certificate.hpp"

#include "../Logger/Logger.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <random>
#include <string>

namespace {

constexpr const char* kCertFile = "growtopia.pem";
constexpr const char* kKeyFile = "growtopia.key.pem";
constexpr long kValidityDays = 730;

using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
using KeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

std::string ToHexUpper(const unsigned char* data, size_t length) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(length * 2);
    for (size_t i = 0; i < length; ++i) {
        out.push_back(kHex[data[i] >> 4]);
        out.push_back(kHex[data[i] & 0x0F]);
    }
    return out;
}

X509Ptr LoadCert(const std::string& path) {
    FILE* fp = nullptr;
    if (fopen_s(&fp, path.c_str(), "rb") != 0 || !fp) return X509Ptr(nullptr, X509_free);
    X509* cert = PEM_read_X509(fp, nullptr, nullptr, nullptr);
    fclose(fp);
    return X509Ptr(cert, X509_free);
}

KeyPtr LoadKey(const std::string& path) {
    FILE* fp = nullptr;
    if (fopen_s(&fp, path.c_str(), "rb") != 0 || !fp) return KeyPtr(nullptr, EVP_PKEY_free);
    EVP_PKEY* key = PEM_read_PrivateKey(fp, nullptr, nullptr, nullptr);
    fclose(fp);
    return KeyPtr(key, EVP_PKEY_free);
}

/* @important (security): the certificate below gets installed into the
   Windows ROOT store by an elevated process. If a normal user (or a program
   running without admin rights) could put its own pair here, the proxy would
   make Windows trust it. So both files are owned by Administrators, carry a
   protected ACL (the key: Administrators + SYSTEM only), and a pair without
   exactly that is never reused - it is deleted and a new one is made. */
constexpr const wchar_t* kKeySddl = L"O:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)";
constexpr const wchar_t* kCertSddl = L"O:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FR;;;BU)";

bool ApplyProtectedAcl(const std::string& path, const wchar_t* sddl) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr)) return false;
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    PSID owner = nullptr;
    BOOL ownerDefaulted = FALSE;
    const bool parsed = GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) &&
                        GetSecurityDescriptorOwner(sd, &owner, &ownerDefaulted);
    std::wstring wide = std::filesystem::path(path).wstring();
    const DWORD rc = parsed ? SetNamedSecurityInfoW(wide.data(), SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
        owner, nullptr, dacl, nullptr) : ERROR_INVALID_DATA;
    LocalFree(sd);
    return rc == ERROR_SUCCESS;
}

/* Owned by Administrators (or SYSTEM) and with a protected ACL: only an
   elevated process can have made it so. */
bool IsProtectedAdminFile(const std::string& path) {
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const std::wstring wide = std::filesystem::path(path).wstring();
    if (GetNamedSecurityInfoW(wide.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                              &owner, nullptr, nullptr, nullptr, &sd) != ERROR_SUCCESS) return false;
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    const bool ok = owner && GetSecurityDescriptorControl(sd, &control, &revision) &&
                    (control & SE_DACL_PROTECTED) &&
                    (IsWellKnownSid(owner, WinBuiltinAdministratorsSid) || IsWellKnownSid(owner, WinLocalSystemSid));
    LocalFree(sd);
    return ok;
}

bool AddExtension(X509* cert, X509V3_CTX* ctx, int nid, const char* value) {
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, ctx, nid, value);
    if (!ext) return false;
    const int added = X509_add_ext(cert, ext, -1);
    X509_EXTENSION_free(ext);
    return added == 1;
}

}  // namespace

bool Certificate::IsPairUsable(const std::string& certPath, const std::string& keyPath) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(certPath, ec) || !fs::exists(keyPath, ec)) return false;
    if (ec) return false;

    X509Ptr cert = LoadCert(certPath);
    if (!cert) return false;

    /* X509_cmp_current_time() returns <= 0 when the timestamp is in the past,
       which is exactly the "expired" case we care about. */
    if (X509_cmp_current_time(X509_get0_notAfter(cert.get())) <= 0) return false;

    KeyPtr key = LoadKey(keyPath);
    if (!key) return false;

    return X509_check_private_key(cert.get(), key.get()) == 1;
}

std::string Certificate::ThumbprintOf(const std::string& certPath) {
    X509Ptr cert = LoadCert(certPath);
    if (!cert) return {};

    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int digestLength = 0;
    if (X509_digest(cert.get(), EVP_sha1(), digest, &digestLength) != 1) return {};

    return ToHexUpper(digest, digestLength);
}

Certificate::Material Certificate::Ensure(const std::string& directory,
                                          const std::vector<std::string>& hostnames) {
    namespace fs = std::filesystem;

    Material material;
    std::error_code ec;
    fs::create_directories(directory, ec);

    const fs::path dir(directory);
    material.cert_path = (dir / kCertFile).string();
    material.key_path = (dir / kKeyFile).string();

    auto fail = [&material](const char* message) -> Material {
        material.ok = false;
        material.error = message;
        LOG_ERROR("Certificate: {}", message);
        return material;
    };

    /* A previous run already produced a usable pair: reuse it so the thumbprint
       (and therefore the trust the user granted) stays stable across restarts. */
    if (IsPairUsable(material.cert_path, material.key_path) &&
        IsProtectedAdminFile(material.cert_path) && IsProtectedAdminFile(material.key_path)) {
        material.thumbprint = ThumbprintOf(material.cert_path);
        if (!material.thumbprint.empty()) {
            LOG_INFO("Reusing machine-local certificate [{}]", material.thumbprint);
            material.ok = true;
            return material;
        }
        LOG_WARN("Existing certificate could not be read back, regenerating it");
    }

    if (hostnames.empty()) return fail("no hostnames supplied for the certificate SAN");

    /* Whatever is there is not ours to trust: remove it first (overwriting
       would keep the old owner and permissions of the files). */
    if (fs::exists(material.cert_path, ec) || fs::exists(material.key_path, ec)) {
        LOG_WARN("Certificate files are missing, expired or not protected - making a new pair");
        fs::remove(material.cert_path, ec);
        fs::remove(material.key_path, ec);
        if (fs::exists(material.cert_path, ec) || fs::exists(material.key_path, ec))
            return fail("could not remove the old certificate files");
    }

    KeyPtr key(EVP_PKEY_Q_keygen(nullptr, nullptr, "RSA", static_cast<size_t>(2048)), EVP_PKEY_free);
    if (!key) return fail("EVP_PKEY_Q_keygen(RSA 2048) failed");

    X509Ptr cert(X509_new(), X509_free);
    if (!cert) return fail("X509_new failed");

    X509_set_version(cert.get(), 2);

    std::random_device rd;
    const long serial = static_cast<long>(rd() & 0x7FFFFFFF);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), serial > 0 ? serial : 1);

    X509_gmtime_adj(X509_getm_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), kValidityDays * 24 * 60 * 60);

    if (X509_set_pubkey(cert.get(), key.get()) != 1) return fail("X509_set_pubkey failed");

    X509_NAME* subject = X509_get_subject_name(cert.get());
    if (!subject) return fail("X509_get_subject_name failed");

    struct Entry { const char* field; const char* value; };
    const Entry entries[] = {
        { "C", "US" },
        { "ST", "CA" },
        { "L", "LA" },
        { "O", "Growtopia" },
        { "CN", hostnames.front().c_str() },
    };
    for (const Entry& entry : entries) {
        const int added = X509_NAME_add_entry_by_txt(
            subject, entry.field, MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>(entry.value), -1, -1, 0);
        if (added != 1) return fail("X509_NAME_add_entry_by_txt failed");
    }
    X509_set_issuer_name(cert.get(), subject);

    std::string san = "DNS:" + hostnames.front();
    for (size_t i = 1; i < hostnames.size(); ++i) san += ",DNS:" + hostnames[i];

    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, cert.get(), cert.get(), nullptr, nullptr, 0);

    /* Profile matched to the certificate the upstream project shipped, byte for
       byte in terms of extensions: basicConstraints=critical,CA:TRUE + SAN.
       Nothing else. keyUsage/extKeyUsage were deliberately NOT added: the
       original had none, and a critical keyUsage without keyEncipherment can
       make older TLS clients reject the handshake. */
    if (!AddExtension(cert.get(), &ctx, NID_subject_alt_name, san.c_str()) ||
        !AddExtension(cert.get(), &ctx, NID_basic_constraints, "critical,CA:TRUE")) {
        return fail("could not attach one of the X509v3 extensions");
    }

    if (X509_sign(cert.get(), key.get(), EVP_sha256()) == 0) return fail("X509_sign failed");

    FILE* certFile = nullptr;
    if (fopen_s(&certFile, material.cert_path.c_str(), "wb") != 0 || !certFile) {
        return fail("could not open the certificate file for writing");
    }
    const int certWritten = PEM_write_X509(certFile, cert.get());
    fclose(certFile);
    if (certWritten != 1) {
        fs::remove(material.cert_path, ec);
        return fail("PEM_write_X509 failed");
    }

    FILE* keyFile = nullptr;
    if (fopen_s(&keyFile, material.key_path.c_str(), "wb") != 0 || !keyFile) {
        fs::remove(material.cert_path, ec);
        return fail("could not open the private key file for writing");
    }
    const int keyWritten = PEM_write_PrivateKey(keyFile, key.get(), nullptr, nullptr, 0, nullptr, nullptr);
    fclose(keyFile);
    if (keyWritten != 1) {
        fs::remove(material.cert_path, ec);
        fs::remove(material.key_path, ec);
        return fail("PEM_write_PrivateKey failed");
    }

    if (!ApplyProtectedAcl(material.key_path, kKeySddl) || !ApplyProtectedAcl(material.cert_path, kCertSddl))
        LOG_WARN("Could not protect the certificate files; a new pair will be made on the next start");

    material.thumbprint = ThumbprintOf(material.cert_path);
    if (material.thumbprint.empty()) return fail("could not compute the certificate thumbprint");

    LOG_WARN("Generated a machine-local certificate [{}] valid for {} days", material.thumbprint, kValidityDays);
    material.ok = true;
    return material;
}

