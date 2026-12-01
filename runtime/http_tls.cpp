#include "http_transport.h"
#include "byte_buffer.h"
#include "managed.h"
#include "strings.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <memory>
#include <new>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <wincrypt.h>
#endif

extern "C" X509_STORE* lyraCryptoTrustStoreRetain(void* store);

namespace {

namespace http = lyraRuntime::http;
using http::TlsProgress;
using http::TlsStep;

struct Connection { SSL* ssl; BIO* wire; };

Connection* openConnection(SSL_CTX* context, bool server) {
    constexpr std::size_t bioLimit = 32 * 1024;
    auto connection = std::unique_ptr<Connection>(new (std::nothrow) Connection{});
    if (!connection) return nullptr;
    connection->ssl = SSL_new(context);
    if (!connection->ssl) return nullptr;
    BIO* engine;
    if (BIO_new_bio_pair(&engine, bioLimit, &connection->wire, bioLimit) != 1) {
        SSL_free(connection->ssl);
        return nullptr;
    }
    SSL_set_bio(connection->ssl, engine, engine);
    if (server) SSL_set_accept_state(connection->ssl);
    else SSL_set_connect_state(connection->ssl);
    SSL_set_mode(connection->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_RELEASE_BUFFERS);
    return connection.release();
}

void* open(void* context) { return openConnection(static_cast<SSL_CTX*>(context), true); }

std::size_t feed(void* state, const char* bytes, std::size_t size) {
    auto* wire = static_cast<Connection*>(state)->wire;
    auto available = std::min(size, BIO_ctrl_get_write_guarantee(wire));
    std::size_t consumed = 0;
    if (available) BIO_write_ex(wire, bytes, available, &consumed);
    return consumed;
}

std::size_t flush(void* state, char* bytes, std::size_t size) {
    auto* wire = static_cast<Connection*>(state)->wire;
    std::size_t count = 0;
    if (BIO_ctrl_pending(wire)) BIO_read_ex(wire, bytes, size, &count);
    return count;
}

void endInput(void* state) { BIO_shutdown_wr(static_cast<Connection*>(state)->wire); }

TlsStep progress(SSL* ssl, int result, std::size_t count = 0) {
    if (result > 0) return {TlsProgress::Done, count};
    switch (SSL_get_error(ssl, result)) {
        case SSL_ERROR_WANT_READ: return {TlsProgress::WantInput};
        case SSL_ERROR_WANT_WRITE: return {TlsProgress::WantOutput};
        case SSL_ERROR_ZERO_RETURN: return {TlsProgress::End};
        default: return {TlsProgress::Failed};
    }
}

TlsStep handshake(void* state) {
    auto* ssl = static_cast<Connection*>(state)->ssl;
    ERR_clear_error();
    return progress(ssl, SSL_do_handshake(ssl));
}

TlsStep read(void* state, char* bytes, std::size_t size) {
    auto* ssl = static_cast<Connection*>(state)->ssl;
    std::size_t count = 0;
    ERR_clear_error();
    auto result = SSL_read_ex(ssl, bytes, size, &count);
    return progress(ssl, result, count);
}

TlsStep write(void* state, const char* bytes, std::size_t size) {
    auto* ssl = static_cast<Connection*>(state)->ssl;
    std::size_t count = 0;
    ERR_clear_error();
    auto result = SSL_write_ex(ssl, bytes, size, &count);
    return progress(ssl, result, count);
}

TlsStep shutdown(void* state) {
    auto* ssl = static_cast<Connection*>(state)->ssl;
    ERR_clear_error();
    auto result = SSL_shutdown(ssl);
    return result >= 0 ? TlsStep{TlsProgress::Done} : progress(ssl, result);
}

void releaseConnection(void* state) {
    auto* connection = static_cast<Connection*>(state);
    SSL_free(connection->ssl);
    BIO_free(connection->wire);
    delete connection;
}

void releaseListener(void* state) { SSL_CTX_free(static_cast<SSL_CTX*>(state)); }

bool http2(void* state) {
    const unsigned char* selected = nullptr;
    unsigned length = 0;
    SSL_get0_alpn_selected(static_cast<Connection*>(state)->ssl, &selected, &length);
    return length == 2 && selected[0] == 'h' && selected[1] == '2';
}

constexpr http::Transport transport{open, feed, flush, endInput, handshake, read, write, shutdown, releaseConnection, releaseListener, http2};

constexpr std::array<unsigned char, 12> protocols{2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};

int negotiateProtocol(SSL*, const unsigned char** output, unsigned char* length, const unsigned char* input, unsigned size, void* first) {
    const auto* supported = static_cast<const unsigned char*>(first);
    auto remaining = static_cast<unsigned>(protocols.data() + protocols.size() - supported);
    unsigned char* selected = nullptr;
    if (SSL_select_next_proto(&selected, length, supported, remaining, input, size) != OPENSSL_NPN_NEGOTIATED)
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    *output = selected;
    return SSL_TLSEXT_ERR_OK;
}

bool trim(std::string_view& pem) {
    auto begin = pem.find_first_not_of(" \t\r\n");
    pem.remove_prefix(begin == pem.npos ? pem.size() : begin);
    return !pem.empty();
}

bool loadChain(SSL_CTX* context, std::string_view pem) {
    constexpr std::string_view begin = "-----BEGIN CERTIFICATE-----", end = "-----END CERTIFICATE-----";
    bool leaf = true;
    while (trim(pem)) {
        if (!pem.starts_with(begin)) return false;
        auto marker = pem.find(end, begin.size());
        if (marker == pem.npos) return false;
        auto length = marker + end.size();
        auto input = std::unique_ptr<BIO, decltype(&BIO_free)>(BIO_new_mem_buf(pem.data(), static_cast<int>(length)), BIO_free);
        if (!input) return false;
        auto cert = std::unique_ptr<X509, decltype(&X509_free)>(PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr), X509_free);
        if (!cert) return false;
        if (leaf) {
            if (SSL_CTX_use_certificate(context, cert.get()) != 1) return false;
            leaf = false;
        } else if (SSL_CTX_add1_chain_cert(context, cert.get()) != 1) return false;
        pem.remove_prefix(length);
    }
    return !leaf;
}

bool loadKey(SSL_CTX* context, std::string_view pem) {
    if (!trim(pem) || !pem.starts_with("-----BEGIN ")) return false;
    auto input = std::unique_ptr<BIO, decltype(&BIO_free)>(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
    if (!input) return false;
    auto key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>(PEM_read_bio_PrivateKey(input.get(), nullptr,
        [](char*, int, int, void*) { return 0; }, nullptr), EVP_PKEY_free);
    if (!key) return false;
    pem.remove_prefix(pem.size() - BIO_ctrl_pending(input.get()));
    return !trim(pem) && SSL_CTX_use_PrivateKey(context, key.get()) == 1 && SSL_CTX_check_private_key(context) == 1;
}

void* configurationError(std::string_view detail) {
    return lyraHttpListenFailure(http::tlsConfig, lyraStringFromBytes(detail.data(), detail.size()));
}

using ContextPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
constexpr std::size_t pemLimit = 4 * 1024 * 1024;
std::string_view text(const void* value) { return {lyraStringBytes(value), lyraStringLength(value)}; }

ContextPtr context(bool server) {
    ContextPtr result{nullptr, SSL_CTX_free};
    if (OPENSSL_init_ssl(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr) != 1) return result;
    result.reset(SSL_CTX_new(server ? TLS_server_method() : TLS_client_method()));
    if (!result || SSL_CTX_set_min_proto_version(result.get(), TLS1_2_VERSION) != 1 ||
        SSL_CTX_set_max_proto_version(result.get(), TLS1_3_VERSION) != 1 ||
        SSL_CTX_set_cipher_list(result.get(), "ECDHE+AESGCM:ECDHE+CHACHA20") != 1) return {nullptr, SSL_CTX_free};
    SSL_CTX_set_options(result.get(), SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
    if (server) SSL_CTX_set_options(result.get(), SSL_OP_CIPHER_SERVER_PREFERENCE);
    return result;
}

bool loadTrust(SSL_CTX* state, std::string_view pem) {
    auto* store = SSL_CTX_get_cert_store(state);
    if (pem.empty()) {
#ifdef _WIN32
        auto* roots = CertOpenSystemStoreW(0, L"ROOT");
        if (!roots) return false;
        PCCERT_CONTEXT native = nullptr;
        unsigned loaded = 0;
        while ((native = CertEnumCertificatesInStore(roots, native))) {
            auto* begin = native->pbCertEncoded;
            const unsigned char* position = begin;
            auto* certificate = d2i_X509(nullptr, &position, native->cbCertEncoded);
            if (certificate) { loaded += X509_STORE_add_cert(store, certificate) == 1; X509_free(certificate); }
        }
        CertCloseStore(roots, 0);
        ERR_clear_error();
        return loaded > 0;
#else
        return SSL_CTX_set_default_verify_paths(state) == 1;
#endif
    }
    if (pem.size() > pemLimit) return false;
    auto input = std::unique_ptr<BIO, decltype(&BIO_free)>(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
    if (!input) return false;
    unsigned loaded = 0;
    while (auto* certificate = PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr)) {
        loaded += X509_STORE_add_cert(store, certificate) == 1;
        X509_free(certificate);
    }
    ERR_clear_error();
    return loaded > 0;
}

struct Engine {
    Connection* wire{};
    std::vector<unsigned char> protocols;
    struct NamedContext { std::string name; ContextPtr context; };
    std::vector<NamedContext> named;
};

bool validIdentityName(std::string_view name) {
    if (name.empty() || name.size() > 253) return false;
    if (name.starts_with("*.")) {
        name.remove_prefix(2);
        if (name.find('.') == name.npos) return false;
    }
    for (;;) {
        const auto dot = name.find('.');
        const auto label = name.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
        if (!std::ranges::all_of(label, [](char byte) {
            return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '-';
        })) return false;
        if (dot == name.npos) return true;
        name.remove_prefix(dot + 1);
    }
}

void lowerAscii(std::string& name) {
    for (auto& byte : name) if (byte >= 'A' && byte <= 'Z') byte += 'a' - 'A';
}

bool useIdentity(SSL* ssl, SSL_CTX* credentials) {
    STACK_OF(X509)* intermediates = nullptr;
    SSL_CTX_get0_chain_certs(credentials, &intermediates);
    return SSL_use_cert_and_key(ssl, SSL_CTX_get0_certificate(credentials),
        SSL_CTX_get0_privatekey(credentials), intermediates, 1) == 1;
}

int chooseIdentity(SSL* ssl, int*, void* data) {
    const auto& engine = *static_cast<Engine*>(data);
    const auto* raw = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    if (!raw) return SSL_TLSEXT_ERR_OK;
    std::string name(raw);
    lowerAscii(name);
    const auto exact = std::ranges::find(engine.named, name, &Engine::NamedContext::name);
    auto selected = exact;
    const auto dot = name.find('.');
    if (selected == engine.named.end() && dot != name.npos) {
        const auto wildcard = "*" + name.substr(dot);
        selected = std::ranges::find(engine.named, wildcard, &Engine::NamedContext::name);
    }
    if (selected == engine.named.end()) return SSL_TLSEXT_ERR_OK;
    // Keep the connection's trust store and verification policy when SNI selects a certificate.
    return useIdentity(ssl, selected->context.get()) ? SSL_TLSEXT_ERR_OK : SSL_TLSEXT_ERR_ALERT_FATAL;
}

bool validAlpn(std::string_view wire) {
    if (wire.size() > UINT16_MAX) return false;
    while (!wire.empty()) {
        auto count = static_cast<unsigned char>(wire.front());
        if (!count || count >= wire.size()) return false;
        wire.remove_prefix(count + 1);
    }
    return true;
}

int selectAlpn(SSL*, const unsigned char** output, unsigned char* length, const unsigned char* input, unsigned size, void* data) {
    const auto& offered = static_cast<Engine*>(data)->protocols;
    if (offered.empty()) return SSL_TLSEXT_ERR_NOACK;
    unsigned char* selected = nullptr;
    if (SSL_select_next_proto(&selected, length, offered.data(), static_cast<unsigned>(offered.size()), input, size) != OPENSSL_NPN_NEGOTIATED)
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    *output = selected;
    return SSL_TLSEXT_ERR_OK;
}

int64_t outcome(TlsStep result) {
    switch (result.progress) {
        case TlsProgress::Done: return result.bytes;
        case TlsProgress::WantInput: return -1;
        case TlsProgress::WantOutput: return -2;
        case TlsProgress::End: return -3;
        case TlsProgress::Failed:
            return ERR_GET_REASON(ERR_peek_last_error()) == SSL_R_UNEXPECTED_EOF_WHILE_READING ? -5 : -4;
    }
    std::abort();
}

}

extern "C" void* lyraHttpTlsListen(const void* host, std::int64_t port, const void* chain, const void* key, const http::ServerOptions* options) {
    auto chainSize = lyraStringLength(chain), keySize = lyraStringLength(key);
    if (chainSize == 0 || chainSize > pemLimit || keySize == 0 || keySize > pemLimit)
        return configurationError("certificate chain and private key must each be 1 byte to 4 MiB");
    auto state = context(true);
    if (!state) return configurationError("cannot configure TLS 1.2/1.3");
    SSL_CTX_set_alpn_select_cb(state.get(), negotiateProtocol, const_cast<unsigned char*>(protocols.data() + (options->enableHttp2 ? 0 : 3)));
    if (!loadChain(state.get(), {lyraStringBytes(chain), chainSize})) return configurationError("invalid PEM certificate chain");
    if (!loadKey(state.get(), {lyraStringBytes(key), keySize})) return configurationError("invalid or mismatched PEM private key");
    return lyraHttpListenWithTransport(host, port, options, &transport, state.release());
}

extern "C" Engine* lyraTlsEngine(uint8_t server, const void* hostname, const void* firstPem, const void* secondPem, const void* alpn,
                                 uint8_t customTrust) {
    auto first = text(firstPem), second = text(secondPem), name = text(hostname), offers = text(alpn);
    if (first.size() > pemLimit || second.size() > pemLimit || !validAlpn(offers)) return nullptr;
    auto state = context(server);
    if (!state) return nullptr;
    auto result = std::make_unique<Engine>();
    result->protocols.assign(offers.begin(), offers.end());
    if (server) {
        if (!loadChain(state.get(), first) || !loadKey(state.get(), second)) return nullptr;
        if (!offers.empty()) SSL_CTX_set_alpn_select_cb(state.get(), selectAlpn, result.get());
    } else {
        if (name.empty() || name.find('\0') != name.npos || (!customTrust && !loadTrust(state.get(), first))) return nullptr;
        SSL_CTX_set_verify(state.get(), SSL_VERIFY_PEER, nullptr);
    }
    auto connection = std::unique_ptr<Connection, decltype(&releaseConnection)>(openConnection(state.get(), server), releaseConnection);
    if (!connection) return nullptr;
    if (!server) {
        auto host = std::string(name);
        std::array<unsigned char, 16> ip;
        auto* ssl = connection->ssl;
        if (uv_inet_pton(AF_INET, host.c_str(), ip.data()) == 0 || uv_inet_pton(AF_INET6, host.c_str(), ip.data()) == 0) {
            if (!X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host.c_str())) return nullptr;
        } else {
            SSL_set_hostflags(ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
            if (!SSL_set1_host(ssl, host.c_str()) || !SSL_set_tlsext_host_name(ssl, host.c_str())) return nullptr;
        }
        if (!offers.empty() && SSL_set_alpn_protos(ssl, result->protocols.data(), static_cast<unsigned>(offers.size())) != 0) return nullptr;
    }
    auto* engine = ::new (lyraGcAllocAtomic(sizeof(Engine))) Engine(std::move(*result));
    engine->wire = connection.release();
    if (server && !offers.empty()) SSL_CTX_set_alpn_select_cb(state.get(), selectAlpn, engine);
    lyraRuntime::GcNativeRoots roots(engine);
    lyraGcFinalizeUnordered(engine, [](void* data, void*) {
        auto* engine = static_cast<Engine*>(data);
        if (engine->wire) releaseConnection(engine->wire);
        engine->~Engine();
    });
    return engine;
}

extern "C" uint8_t lyraTlsClientIdentity(Engine* engine, const void* certificateChain, const void* privateKey) {
    const auto chain = text(certificateChain), key = text(privateKey);
    if (chain.empty() || chain.size() > pemLimit || key.empty() || key.size() > pemLimit) return false;
    auto selected = context(false);
    if (!selected || !loadChain(selected.get(), chain) || !loadKey(selected.get(), key)) return false;
    return useIdentity(engine->wire->ssl, selected.get());
}

extern "C" uint8_t lyraTlsTrustStore(Engine* engine, void* store) {
    auto retained = std::unique_ptr<X509_STORE, decltype(&X509_STORE_free)>(lyraCryptoTrustStoreRetain(store), X509_STORE_free);
    return retained && SSL_set1_verify_cert_store(engine->wire->ssl, retained.get()) == 1;
}

extern "C" uint8_t lyraTlsClientAuthentication(Engine* engine, void* store, uint8_t required) {
    if (!lyraTlsTrustStore(engine, store)) return false;
    SSL_set_verify(engine->wire->ssl, SSL_VERIFY_PEER | (required ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0), nullptr);
    return true;
}

extern "C" uint8_t lyraTlsNamedIdentity(Engine* engine, const void* serverName, const void* certificateChain, const void* privateKey) {
    const auto name = text(serverName), chain = text(certificateChain), key = text(privateKey);
    if (!validIdentityName(name) || chain.empty() || chain.size() > pemLimit || key.empty() || key.size() > pemLimit || engine->named.size() >= 64)
        return false;
    std::string canonical(name);
    lowerAscii(canonical);
    if (std::ranges::find(engine->named, canonical, &Engine::NamedContext::name) != engine->named.end()) return false;
    auto selected = context(true);
    if (!selected || !loadChain(selected.get(), chain) || !loadKey(selected.get(), key)) return false;
    engine->named.push_back({std::move(canonical), std::move(selected)});
    auto* state = SSL_get_SSL_CTX(engine->wire->ssl);
    SSL_CTX_set_tlsext_servername_callback(state, chooseIdentity);
    SSL_CTX_set_tlsext_servername_arg(state, engine);
    return true;
}

extern "C" void lyraTlsRelease(Engine* engine) {
    if (engine->wire) releaseConnection(std::exchange(engine->wire, nullptr));
    engine->named.clear();
}

extern "C" int64_t lyraTlsHandshake(Engine* engine) { return outcome(handshake(engine->wire)); }
extern "C" int64_t lyraTlsShutdown(Engine* engine) { return outcome(shutdown(engine->wire)); }
extern "C" void lyraTlsEndInput(Engine* engine) { endInput(engine->wire); }

extern "C" int64_t lyraTlsFeed(Engine* engine, const LyraByteSlice* input) {
    lyraRuntime::BufferLease lease(*input, false);
    return lease ? static_cast<int64_t>(feed(engine->wire, lease.data(), input->size)) : -6;
}

extern "C" int64_t lyraTlsFlush(Engine* engine, const LyraByteSlice* destination) {
    lyraRuntime::BufferLease lease(*destination, true);
    return lease ? static_cast<int64_t>(flush(engine->wire, lease.writableData(), destination->size)) : -6;
}

extern "C" int64_t lyraTlsRead(Engine* engine, const LyraByteSlice* destination) {
    lyraRuntime::BufferLease lease(*destination, true);
    return lease ? outcome(read(engine->wire, lease.writableData(), destination->size)) : -6;
}

extern "C" int64_t lyraTlsWrite(Engine* engine, const LyraByteSlice* source) {
    lyraRuntime::BufferLease lease(*source, false);
    return lease ? outcome(write(engine->wire, lease.data(), source->size)) : -6;
}

extern "C" const void* lyraTlsAlpn(Engine* engine) {
    const unsigned char* selected = nullptr;
    unsigned size = 0;
    SSL_get0_alpn_selected(engine->wire->ssl, &selected, &size);
    return lyraStringFromBytes(reinterpret_cast<const char*>(selected), size);
}

extern "C" const void* lyraTlsPeerDer(Engine* engine) {
    auto cert = std::unique_ptr<X509, decltype(&X509_free)>(SSL_get1_peer_certificate(engine->wire->ssl), X509_free);
    const auto bytes = cert ? i2d_X509(cert.get(), nullptr) : 0;
    if (bytes <= 0) return lyraStringFromBytes(nullptr, 0);
    std::vector<unsigned char> output(bytes);
    auto* cursor = output.data();
    if (i2d_X509(cert.get(), &cursor) != bytes) return lyraStringFromBytes(nullptr, 0);
    return lyraStringFromBytes(reinterpret_cast<const char*>(output.data()), output.size());
}
