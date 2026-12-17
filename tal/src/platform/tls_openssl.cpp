#include "tal/tls.hpp"

#if !defined(_WIN32) && defined(TAL_OPENSSL)

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/pkcs12.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include "tal/crypto.hpp"
#include "tal/net.hpp"
#include "tal/trouble.hpp"

// TLS of libssl (OpenSSL 3), the built-in adapter outside Windows where the build finds it
// (TAL_OPENSSL), ported from talcite-adapters' openssl. The library never sees a socket: it gets
// two memory buffers, ciphertext comes in through one and goes out through the other, and tal does
// the rest. TLS 1.2 or newer; a client always checks the server's certificate and its name (or its
// address), against the system's roots (OpenSSL's default places, /etc/ssl/certs) or against those
// given instead, and nothing turns the check off; a server shows the identity given as PKCS#12,
// its password wiped at once and its key only in memory.
namespace tal::net {

namespace {

// This thread's errors of OpenSSL as one sentence, emptying them.
[[nodiscard]] std::string spoken() {
    std::string made;

    while (const unsigned long why = ERR_get_error()) {
        char said[256]{};

        ERR_error_string_n(why, said, sizeof said);

        if (!made.empty()) made += "; ";

        made += said;
    }

    return made.empty() ? std::string{"OpenSSL failed."} : made;
}

// The kind of trouble of a failed exchange whose first error has the reason `reason`: a
// certificate that did not pass is denied; no common version or cipher is unsupported; the rest is
// broken.
[[nodiscard]] Kind exchange_kind(int reason) {
    switch (reason) {
        case SSL_R_CERTIFICATE_VERIFY_FAILED: return Kind::denied;
        case SSL_R_SSLV3_ALERT_HANDSHAKE_FAILURE:
        case SSL_R_TLSV1_ALERT_PROTOCOL_VERSION:
        case SSL_R_NO_SHARED_CIPHER:
        case SSL_R_UNSUPPORTED_PROTOCOL: return Kind::unsupported;
        default: return Kind::broken;
    }
}

// Whether `host` is an address rather than a name.
[[nodiscard]] bool numbered(const std::string& host) {
    try {
        (void)net::Address{host, 0};

        return true;
    } catch (const Trouble&) {
        return false;
    }
}

// One side of one connection, over two memory buffers.
class Session final : public net::Session {
public:
    // A client of the server `host`, or a server (`client` false), of the context `held`; the
    // trouble `refused` instead, when the adapter could not be set up.
    Session(SSL_CTX* held, bool client, const std::string& host, std::optional<Trouble> refused) : failed_(std::move(refused)) {
        if (failed_) return;

        if (held == nullptr) {
            failed_ = Trouble{Kind::broken, "OpenSSL gave no context."};

            return;
        }

        ssl_ = SSL_new(held);
        rbio_ = BIO_new(BIO_s_mem());
        wbio_ = BIO_new(BIO_s_mem());

        if (ssl_ == nullptr || rbio_ == nullptr || wbio_ == nullptr) {
            failed_ = Trouble{Kind::broken, spoken()};

            BIO_free(rbio_);
            BIO_free(wbio_);
            SSL_free(ssl_);

            ssl_ = nullptr;

            return;
        }

        SSL_set_bio(ssl_, rbio_, wbio_);

        if (!client) {
            SSL_set_accept_state(ssl_);

            return;
        }

        SSL_set_connect_state(ssl_);
        SSL_set_verify(ssl_, SSL_VERIFY_PEER, nullptr);

        if (host.empty()) {
            failed_ = Trouble{Kind::other, "A secure connection needs the server's name."};

            return;
        }

        if (numbered(host)) {
            (void)X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl_), host.c_str());
        } else {
            (void)SSL_set_tlsext_host_name(ssl_, host.c_str());
            (void)SSL_set1_host(ssl_, host.c_str());
        }
    }

    // Frees the connection with its buffers, which it owns.
    ~Session() override {
        if (ssl_ != nullptr) SSL_free(ssl_);
    }

    // Whether the handshake is over.
    [[nodiscard]] bool ready() const override { return ssl_ != nullptr && !failed_ && SSL_is_init_finished(ssl_) != 0; }

    // Gives what came from the other side to OpenSSL.
    void push(Bytes given) override {
        if (ssl_ == nullptr || given.empty()) return;

        (void)BIO_write(rbio_, given.data(), static_cast<int>(given.size()));
    }

    // What there is to send, driving the handshake while it lasts.
    [[nodiscard]] Bytes pull() override {
        if (ssl_ == nullptr || failed_) return {};

        if (SSL_is_init_finished(ssl_) == 0) {
            ERR_clear_error();

            if (const int made = SSL_do_handshake(ssl_); made <= 0) keep_trouble(made);
        }

        Bytes made;
        char much[4096];

        for (int came = BIO_read(wbio_, much, sizeof much); came > 0; came = BIO_read(wbio_, much, sizeof much)) {
            const auto* what = reinterpret_cast<const std::byte*>(much);

            made.insert(made.end(), what, what + came);
        }

        return made;
    }

    // Encrypts `given`; its records wait for `pull`.
    void write(Bytes given) override {
        if (ssl_ == nullptr || failed_ || given.empty()) return;

        for (std::size_t at = 0; at < given.size();) {
            ERR_clear_error();

            const int made = SSL_write(ssl_, given.data() + at, static_cast<int>(given.size() - at));

            if (made <= 0) {
                keep_trouble(made);

                return;
            }

            at += static_cast<std::size_t>(made);
        }
    }

    // All the plaintext the records that came give.
    [[nodiscard]] Bytes read() override {
        if (ssl_ == nullptr || failed_) return {};

        Bytes made;
        char much[4096];

        for (;;) {
            ERR_clear_error();

            const int came = SSL_read(ssl_, much, sizeof much);

            if (came <= 0) {
                keep_trouble(came);

                return made;
            }

            const auto* what = reinterpret_cast<const std::byte*>(much);

            made.insert(made.end(), what, what + came);
        }
    }

    // Says goodbye, once the handshake is over.
    void close() override {
        if (ssl_ != nullptr && !failed_ && SSL_is_init_finished(ssl_) != 0) (void)SSL_shutdown(ssl_);
    }

    // Whether the other side said goodbye.
    [[nodiscard]] bool closed() const override { return ssl_ != nullptr && (SSL_get_shutdown(ssl_) & SSL_RECEIVED_SHUTDOWN) != 0; }

    // What went wrong, if anything.
    [[nodiscard]] std::optional<Trouble> failed() const override { return failed_; }

private:
    // Keeps the trouble of the call that gave `made`; waiting for more and the other side's goodbye
    // are none.
    void keep_trouble(int made) {
        const int why = SSL_get_error(ssl_, made);

        if (why == SSL_ERROR_WANT_READ || why == SSL_ERROR_WANT_WRITE || why == SSL_ERROR_ZERO_RETURN || why == SSL_ERROR_NONE) return;

        if (failed_) return;

        // The reason is read before `spoken` empties the errors; a certificate that did not pass
        // says the reason its check gave instead.
        const Kind kind = exchange_kind(ERR_GET_REASON(ERR_peek_error()));
        const std::string checked = kind == Kind::denied ? std::string{"The certificate does not pass: "} + X509_verify_cert_error_string(SSL_get_verify_result(ssl_)) + "." : std::string{};
        const std::string heard = spoken();

        failed_ = Trouble{kind, checked.empty() ? heard : checked};
    }

    SSL* ssl_ = nullptr;
    BIO* rbio_ = nullptr;
    BIO* wbio_ = nullptr;
    std::optional<Trouble> failed_;
};

// The TLS of libssl, with what it was given.
class Libssl final : public net::Tls {
public:
    // The context shared by the connections: TLS 1.2 or newer, the roots given or the system's,
    // and the identity given. What cannot be read refuses the sessions that need it.
    explicit Libssl(net::Credentials given) : held_(SSL_CTX_new(TLS_method())) {
        if (held_ == nullptr) {
            unset_ = Trouble{Kind::broken, spoken()};

            return;
        }

        (void)SSL_CTX_set_min_proto_version(held_, TLS1_2_VERSION);

        if (given.trusted.empty()) {
            (void)SSL_CTX_set_default_verify_paths(held_);
        } else if (!trusting(given.trusted)) {
            untrusted_ = Trouble{Kind::malformed, "No trusted certificate could be read."};
        }

        if (!given.identity.empty()) take_identity(given.identity, given.password);

        crypto::wipe(given.password);
    }

    // Frees the context; the sessions hold it too.
    ~Libssl() override {
        if (held_ != nullptr) SSL_CTX_free(held_);
    }

    Libssl(const Libssl&) = delete;
    Libssl& operator=(const Libssl&) = delete;

    // The version of OpenSSL it was built with.
    [[nodiscard]] std::string_view name() const override { return OPENSSL_VERSION_TEXT; }

    // A client of the server `host`.
    [[nodiscard]] std::unique_ptr<net::Session> client(std::string host) override {
        return std::make_unique<Session>(held_, true, host, unset_ ? unset_ : untrusted_);
    }

    // A server, with the identity given.
    [[nodiscard]] std::unique_ptr<net::Session> server() override {
        std::optional<Trouble> refused = unset_ ? unset_ : unknown_;

        if (!refused && !known_) refused = Trouble{Kind::missing, "The server has no identity."};

        return std::make_unique<Session>(held_, false, std::string{}, refused);
    }

private:
    // Trusts the certificates of the PEM text `trusted` instead of the system's; false when none
    // could be read.
    [[nodiscard]] bool trusting(const std::string& trusted) {
        BIO* text = BIO_new_mem_buf(trusted.data(), static_cast<int>(trusted.size()));

        if (text == nullptr) return false;

        X509_STORE* store = X509_STORE_new();
        int many = 0;

        while (X509* one = PEM_read_bio_X509(text, nullptr, nullptr, nullptr)) {
            if (X509_STORE_add_cert(store, one) == 1) ++many;

            X509_free(one);
        }

        BIO_free(text);
        ERR_clear_error();
        SSL_CTX_set_cert_store(held_, store);

        return many > 0;
    }

    // Takes the identity of the PKCS#12 bundle `identity` opened with `password`: the certificate,
    // its key, and the authorities in the bundle as the chain shown.
    void take_identity(const Bytes& identity, const std::string& password) {
        const auto* at = reinterpret_cast<const unsigned char*>(identity.data());
        PKCS12* bundle = d2i_PKCS12(nullptr, &at, static_cast<long>(identity.size()));

        if (bundle == nullptr) {
            ERR_clear_error();
            unknown_ = Trouble{Kind::malformed, "The identity is not PKCS#12."};

            return;
        }

        EVP_PKEY* key = nullptr;
        X509* certificate = nullptr;
        STACK_OF(X509)* chain = nullptr;

        if (PKCS12_parse(bundle, password.c_str(), &key, &certificate, &chain) != 1) {
            ERR_clear_error();
            PKCS12_free(bundle);
            unknown_ = Trouble{Kind::denied, "The identity does not open with this password."};

            return;
        }

        PKCS12_free(bundle);

        known_ = key != nullptr && certificate != nullptr && SSL_CTX_use_certificate(held_, certificate) == 1 && SSL_CTX_use_PrivateKey(held_, key) == 1;

        while (chain != nullptr && sk_X509_num(chain) > 0) {
            X509* one = sk_X509_shift(chain);

            if (known_ && SSL_CTX_add_extra_chain_cert(held_, one) == 1) continue;

            X509_free(one);
        }

        sk_X509_free(chain);
        X509_free(certificate);
        EVP_PKEY_free(key);
        ERR_clear_error();

        if (!known_) unknown_ = Trouble{Kind::malformed, "The identity has no certificate with its key."};
    }

    SSL_CTX* held_;
    std::optional<Trouble> unset_;
    std::optional<Trouble> untrusted_;
    std::optional<Trouble> unknown_;
    bool known_ = false;
};

}

// The TLS of libssl, with the system's roots and no identity.
std::shared_ptr<Tls> Tls::builtin() { return std::make_shared<Libssl>(Credentials{}); }

// The TLS of libssl with `given`.
std::shared_ptr<Tls> Tls::builtin(Credentials given) { return std::make_shared<Libssl>(std::move(given)); }

}

#endif
