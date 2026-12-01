#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <curl/curl.h>
#include <openssl/evp.h>
#include <lyra/registry_wire.hpp>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace {

namespace wire = lyra::registry_wire;
namespace fs = std::filesystem;
using std::string;
using std::string_view;

struct Part {
    string name, contentType, filename, bytes;
};

struct Request {
    string method, url, token, etag, body;
    std::uint32_t limit;
    std::vector<Part> parts;
};

bool readRequest(Request& request) {
    auto& input = std::cin;
    std::uint32_t parts;
    if (!wire::readField(input, request.method) || !wire::readField(input, request.url) ||
        !wire::readField(input, request.token) || !wire::readField(input, request.etag) ||
        !wire::readNumber(input, request.limit) || request.limit > wire::maxBodyBytes ||
        !wire::readField(input, request.body, wire::maxBodyBytes) || !wire::readNumber(input, parts) || parts > 3) return false;
    if (request.method != "GET" && request.method != "PUT" && request.method != "POST") return false;
    for (std::uint32_t index = 0; index < parts; ++index) {
        Part part;
        if (!wire::readField(input, part.name) || !wire::readField(input, part.contentType) ||
            !wire::readField(input, part.filename) || !wire::readField(input, part.bytes, wire::maxBodyBytes)) return false;
        request.parts.push_back(std::move(part));
    }
    return input.peek() == std::char_traits<char>::eof() && !input.bad();
}

struct Transfer {
    std::ofstream output;
    std::size_t remaining;
    string etag, contentType, retryAfter, cacheControl;
    bool tooLarge = false;
};

std::size_t writeBody(char* data, std::size_t width, std::size_t count, void* opaque) {
    auto& transfer = *static_cast<Transfer*>(opaque);
    if (!width) return 0;
    if (count > transfer.remaining / width) {
        transfer.tooLarge = true;
        return 0;
    }
    auto size = width * count;
    if (!transfer.output.write(data, size)) return 0;
    transfer.remaining -= size;
    return size;
}

std::size_t readHeader(char* data, std::size_t width, std::size_t count, void* opaque) {
    auto size = width * count;
    auto& transfer = *static_cast<Transfer*>(opaque);
    string_view line(data, size);
    if (line.starts_with("HTTP/")) {
        transfer.etag.clear();
        transfer.contentType.clear();
        transfer.retryAfter.clear();
        transfer.cacheControl.clear();
        return size;
    }
    auto separator = line.find(':');
    if (separator == line.npos || separator > 32 || size > wire::maxFieldBytes) return size;
    string name(line.substr(0, separator));
    for (auto& ch : name) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    auto value = line.substr(separator + 1);
    auto start = value.find_first_not_of(" \t\r\n");
    if (start == value.npos) return size;
    value = value.substr(start, value.find_last_not_of(" \t\r\n") - start + 1);
    if (name == "etag") transfer.etag = value;
    else if (name == "content-type") transfer.contentType = value;
    else if (name == "retry-after") transfer.retryAfter = value;
    else if (name == "cache-control") {
        if (!transfer.cacheControl.empty()) transfer.cacheControl += ',';
        transfer.cacheControl += value;
    }
    return size;
}

using Headers = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>;

bool addHeader(Headers& headers, const string& value) {
    auto* appended = curl_slist_append(headers.get(), value.c_str());
    if (!appended) return false;
    headers.release();
    headers.reset(appended);
    return true;
}

int request(const fs::path& bodyPath, const fs::path& caPath) {
    Request request;
    if (!readRequest(request)) return 1;
    if (curl_global_sslset(CURLSSLBACKEND_OPENSSL, nullptr, nullptr) != CURLSSLSET_OK) return 1;
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return 1;
    struct Global { ~Global() { curl_global_cleanup(); } } initialized;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy(curl_easy_init(), curl_easy_cleanup);
    if (!easy) return 1;

    // Keep room for problem responses even if the requested resource has a smaller limit.
    auto maximum = std::max<std::size_t>(request.limit, 1024 * 1024);
    Transfer transfer{std::ofstream(bodyPath, std::ios::binary | std::ios::trunc), maximum, {}, {}, {}, {}};
    if (!transfer.output) return 1;
    auto status = CURLE_OK;
    auto set = [&](CURLoption option, auto value) {
        if (status == CURLE_OK) status = curl_easy_setopt(easy.get(), option, value);
    };
    set(CURLOPT_URL, request.url.c_str());
    set(CURLOPT_PROTOCOLS_STR, "http,https");
    set(CURLOPT_FOLLOWLOCATION, 0L);
    set(CURLOPT_PATH_AS_IS, 1L);
    set(CURLOPT_CONNECTTIMEOUT_MS, 10000L);
    set(CURLOPT_TIMEOUT_MS, 30000L);
    set(CURLOPT_NOSIGNAL, 1L);
    set(CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(maximum));
    set(CURLOPT_WRITEFUNCTION, writeBody);
    set(CURLOPT_WRITEDATA, &transfer);
    set(CURLOPT_HEADERFUNCTION, readHeader);
    set(CURLOPT_HEADERDATA, &transfer);
    set(CURLOPT_USERAGENT, "Lyra-Registry/1");
    set(CURLOPT_HEADEROPT, CURLHEADER_SEPARATE);
    set(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
    set(CURLOPT_SSL_VERIFYPEER, 1L);
    set(CURLOPT_SSL_VERIFYHOST, 2L);
    if (!caPath.empty()) {
        constexpr std::size_t caLimit = 4 * 1024 * 1024;
        string pem(caLimit + 1, '\0');
        std::ifstream input(caPath, std::ios::binary);
        if (!input) return 1;
        input.read(pem.data(), pem.size());
        auto size = static_cast<std::size_t>(input.gcount());
        if (input.bad() || !size || size > caLimit) return 1;
        curl_blob bundle{pem.data(), size, CURL_BLOB_COPY};
        set(CURLOPT_CAINFO, static_cast<const char*>(nullptr));
        set(CURLOPT_CAPATH, static_cast<const char*>(nullptr));
        set(CURLOPT_CAINFO_BLOB, &bundle);
    }
#ifdef _WIN32
    else {
        set(CURLOPT_SSL_OPTIONS, CURLSSLOPT_NATIVE_CA);
        set(CURLOPT_PROXY_SSL_OPTIONS, CURLSSLOPT_NATIVE_CA);
    }
#endif

    Headers headers(nullptr, curl_slist_free_all);
    if (!request.etag.empty() && !addHeader(headers, "If-None-Match: " + request.etag)) return 1;
    if (!request.token.empty()) {
        if (!addHeader(headers, "Authorization: Bearer " + request.token)) return 1;
        // Credentialed plain HTTP goes directly to a loopback server.
        if (request.url.starts_with("http://")) set(CURLOPT_PROXY, "");
    }
    std::unique_ptr<curl_mime, decltype(&curl_mime_free)> mime(nullptr, curl_mime_free);
    if (request.method != "GET") {
        if (!addHeader(headers, "Expect:")) return 1;
        set(CURLOPT_CUSTOMREQUEST, request.method.c_str());
        if (!request.parts.empty()) {
            mime.reset(curl_mime_init(easy.get()));
            if (!mime) return 1;
            for (const auto& part : request.parts) {
                auto* entry = curl_mime_addpart(mime.get());
                if (!entry || curl_mime_name(entry, part.name.c_str()) != CURLE_OK ||
                    curl_mime_type(entry, part.contentType.c_str()) != CURLE_OK ||
                    (!part.filename.empty() && curl_mime_filename(entry, part.filename.c_str()) != CURLE_OK) ||
                    curl_mime_data(entry, part.bytes.data(), part.bytes.size()) != CURLE_OK) return 1;
            }
            set(CURLOPT_MIMEPOST, mime.get());
        } else {
            if (!request.body.empty() && !addHeader(headers, "Content-Type: application/json")) return 1;
            set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
            set(CURLOPT_POSTFIELDS, request.body.c_str());
        }
    }
    set(CURLOPT_HTTPHEADER, headers.get());
    if (status == CURLE_OK) status = curl_easy_perform(easy.get());
    transfer.output.close();
    if (!transfer.output) return 1;
    long http = 0;
    if (status == CURLE_OK) status = curl_easy_getinfo(easy.get(), CURLINFO_RESPONSE_CODE, &http);
    curl_off_t retrySeconds = 0;
    if (!transfer.retryAfter.empty()) curl_easy_getinfo(easy.get(), CURLINFO_RETRY_AFTER, &retrySeconds);
    auto tooLarge = transfer.tooLarge || status == CURLE_FILESIZE_EXCEEDED ||
        (http >= 200 && http < 300 && maximum - transfer.remaining > request.limit);
    wire::writeNumber(std::cout, status == CURLE_OK ? static_cast<std::uint32_t>(http) : 0);
    wire::writeNumber(std::cout, tooLarge ? 1 : 0);
    wire::writeField(std::cout, transfer.etag);
    wire::writeField(std::cout, transfer.contentType);
    wire::writeField(std::cout, retrySeconds > 0 || transfer.retryAfter == "0" ? std::to_string(retrySeconds) : "");
    wire::writeField(std::cout, transfer.cacheControl);
    wire::writeField(std::cout, status == CURLE_OK ? "" : curl_easy_strerror(status));
    return std::cout.flush() ? 0 : 1;
}

template <typename Char>
bool unhex(std::basic_string_view<Char> text, string& bytes) {
    auto digit = [](Char ch) {
        if (ch >= '0' && ch <= '9') return static_cast<int>(ch - '0');
        if (ch >= 'a' && ch <= 'f') return static_cast<int>(ch - 'a') + 10;
        return -1;
    };
    if (text.size() % 2 != 0) return false;
    for (std::size_t index = 0; index < text.size(); index += 2) {
        auto first = digit(text[index]);
        auto second = digit(text[index + 1]);
        if (first < 0 || second < 0) return false;
        bytes.push_back(static_cast<char>((first << 4) | second));
    }
    return true;
}

template <typename Char>
int verify(const Char* keyHex, const Char* signatureHex, const Char* messageHex) {
    string key, signature, message;
    if (!unhex(std::basic_string_view(keyHex), key) || key.size() != 32 ||
        !unhex(std::basic_string_view(signatureHex), signature) || signature.size() != 64 ||
        !unhex(std::basic_string_view(messageHex), message)) return 1;
    auto* publicKey = reinterpret_cast<const unsigned char*>(key.data());
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, publicKey, key.size()), EVP_PKEY_free);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!pkey || !context || EVP_DigestVerifyInit(context.get(), nullptr, nullptr, nullptr, pkey.get()) != 1) return 1;
    return EVP_DigestVerify(context.get(), reinterpret_cast<const unsigned char*>(signature.data()), signature.size(),
        reinterpret_cast<const unsigned char*>(message.data()), message.size()) == 1 ? 0 : 1;
}

}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    if (argc == 5 && std::wstring_view(argv[1]) == L"verify-ed25519") return verify(argv[2], argv[3], argv[4]);
    if (argc != 3 || std::wstring_view(argv[1]) != L"request" || _setmode(_fileno(stdin), _O_BINARY) == -1 ||
        _setmode(_fileno(stdout), _O_BINARY) == -1) return 1;
    auto ca = _wgetenv(L"LYRA_REGISTRY_CA_FILE");
    return request(fs::path(argv[2]), ca ? fs::path(ca) : fs::path{});
}
#else
int main(int argc, char** argv) {
    if (argc == 5 && string_view(argv[1]) == "verify-ed25519") return verify(argv[2], argv[3], argv[4]);
    if (argc != 3 || string_view(argv[1]) != "request") return 1;
    auto ca = std::getenv("LYRA_REGISTRY_CA_FILE");
    return request(fs::path(argv[2]), ca ? fs::path(ca) : fs::path{});
}
#endif
