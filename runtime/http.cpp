#include "http_fields.h"
#include "http_protocol.h"
#include "managed.h"
#include "strings.h"

#include "net.h"

#include <lyra/http_route.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <string_view>

using namespace lyraRuntime::http;
using lyraRuntime::gcWrite;
using lyra::httpRoute::maxTarget;
using lyra::httpRoute::split;

namespace {

struct PathInteger { int64_t value; bool valid; };
constexpr std::size_t maxHeaderBytes = 32 * 1024;

int append(RequestParser& parsed, std::string& storage, std::size_t limit, const char* data, std::size_t size) {
    if (size > limit - storage.size()) { parsed.error = EMSGSIZE; return -1; }
    storage.append(data, size);
    return 0;
}

int appendHeader(llhttp_t* parser, const char* data, std::size_t size, bool name) {
    auto& parsed = *static_cast<RequestParser*>(parser->data);
    if (parsed.headerCount == maxHeaderFields) { parsed.error = EMSGSIZE; return -1; }
    auto& header = parsed.headers[parsed.headerCount];
    (name ? header.nameSize : header.valueSize) += size;
    return append(parsed, parsed.headerBytes, maxHeaderBytes, data, size);
}

int parseHeaders(const llhttp_t& parser, const RequestParser& parsed);
int setRequestHead(const llhttp_t& parser, const RequestParser& parsed);

constexpr auto parserSettings = [] {
    llhttp_settings_t config{};
    config.on_url = [](llhttp_t* parser, const char* bytes, std::size_t count) {
        auto& parsed = *static_cast<RequestParser*>(parser->data);
        return append(parsed, parsed.target, maxTarget, bytes, count);
    };
    config.on_body = [](llhttp_t* parser, const char* bytes, std::size_t count) {
        auto& parsed = *static_cast<RequestParser*>(parser->data);
        if (count > parsed.maxBodyBytes - parsed.bodyBytes) { parsed.error = EMSGSIZE; return -1; }
        parsed.bodyBytes += count;
        parsed.body.append(bytes, count);
        return 0;
    };
    config.on_chunk_header = [](llhttp_t* parser) {
        auto& parsed = *static_cast<RequestParser*>(parser->data);
        if (parser->content_length <= parsed.maxBodyBytes - parsed.bodyBytes) return 0;
        parsed.error = EMSGSIZE;
        return -1;
    };
    config.on_header_field = [](llhttp_t* parser, const char* bytes, std::size_t count) { return appendHeader(parser, bytes, count, true); };
    config.on_header_value = [](llhttp_t* parser, const char* bytes, std::size_t count) { return appendHeader(parser, bytes, count, false); };
    config.on_header_value_complete = [](llhttp_t* parser) {
        auto& parsed = *static_cast<RequestParser*>(parser->data);
        ++parsed.headerCount;
        return 0;
    };
    config.on_headers_complete = [](llhttp_t* parser) {
        auto& parsed = *static_cast<RequestParser*>(parser->data);
        parsed.error = setRequestHead(*parser, parsed);
        if (parsed.error) return -1;
        parsed.trailersBegin = parsed.headerCount;
        parsed.trailersOffset = parsed.headerBytes.size();
        // The request is complete at this boundary. Leave any following bytes for the connection.
        if (parsed.request.upgradeRequested) {
            parsed.complete = true;
            return static_cast<int>(HPE_PAUSED);
        }
        parser->upgrade = 0;
        parsed.headersPaused = parsed.request.streamingBody && ((parser->flags & F_CHUNKED) ||
            ((parser->flags & F_CONTENT_LENGTH) && parser->content_length != 0));
        return parsed.headersPaused ? static_cast<int>(HPE_PAUSED) : 0;
    };
    config.on_message_complete = [](llhttp_t* parser) { static_cast<RequestParser*>(parser->data)->complete = true; return static_cast<int>(HPE_PAUSED); };
    return config;
}();

std::string_view first(std::string_view input, std::size_t end) { return {input.data(), std::min(end, input.size())}; }

bool fieldEqual(std::string_view left, std::string_view right) {
    auto lower = [](char ch) { return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch; };
    return std::ranges::equal(left, right, [&](char leftByte, char rightByte) { return lower(leftByte) == lower(rightByte); });
}

std::string_view trimField(std::string_view value) {
    auto begin = value.find_first_not_of(" \t");
    if (begin == value.npos) return {};
    return value.substr(begin, value.find_last_not_of(" \t") + 1 - begin);
}

bool validFieldValue(std::string_view value) {
    return std::ranges::all_of(value, [](unsigned char byte) { return (byte >= 0x20 && byte != 0x7f) || byte == '\t'; });
}

bool validFieldName(std::string_view value) {
    return !value.empty() && std::ranges::all_of(value, [](unsigned char byte) {
        return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') ||
            std::string_view("!#$%&'*+-.^_`|~").find(byte) != std::string_view::npos;
    });
}

template<class Visit>
bool headerList(std::string_view value, Visit visit) {
    return split(value, ',', [&](std::string_view part) {
        const auto item = trimField(part);
        return item.empty() || visit(item);
    });
}

bool validUpgradeProtocol(std::string_view protocol) {
    const auto separator = protocol.find('/');
    return validFieldName(first(protocol, separator)) &&
        (separator == protocol.npos || validFieldName(protocol.substr(separator + 1)));
}

bool offersUpgrade(const Request& request, std::string_view protocol) {
    if (!request.upgradeRequested || !validUpgradeProtocol(protocol)) return false;
    const auto selectedName = first(protocol, protocol.find('/'));
    const auto selectedVersion = protocol.substr(selectedName.size());
    for (std::size_t index = 0; index < request.headerCount; ++index) {
        const auto& field = request.headers[index];
        if (!fieldEqual(text(field.name), "Upgrade")) continue;
        if (!headerList(text(field.value), [&](std::string_view candidate) {
            const auto name = first(candidate, candidate.find('/'));
            return !fieldEqual(name, selectedName) || candidate.substr(name.size()) != selectedVersion;
        })) return true;
    }
    return false;
}

const void* decoded(std::string_view input, bool query) {
    std::array<char, maxTarget> bytes;
    auto value = lyra::httpRoute::decode(input, query, bytes);
    return value ? lyraStringFromBytes(value->data(), value->size()) : nullptr;
}

bool pathParts(RequestPath& result, std::string_view input) {
    if (!input.starts_with('/')) return false;
    input.remove_prefix(1);
    auto count = static_cast<std::size_t>(std::ranges::count(input, '/')) + 1;
    auto* segments = lyraGcAllocRefs<const void*>(count);
    gcWrite(&result);
    result.segments = segments;
    return split(input, '/', [&](std::string_view part) {
        auto value = decoded(part, false);
        if (!value) return false;
        gcWrite(result.segments + result.count);
        result.segments[result.count++] = value;
        return true;
    });
}

bool parseTarget(Request* request, std::string_view target) {
    if (target.find('#') != target.npos) return false;
    gcWrite(request);
    auto question = target.find('?');
    if (!pathParts(request->path, first(target, question))) return false;
    if (question == target.npos) return true;
    target.remove_prefix(question + 1);
    auto capacity = static_cast<std::size_t>(std::ranges::count(target, '&')) + 1;
    request->query = fieldArray(capacity);
    return split(target, '&', [&](std::string_view field) {
        if (field.empty()) return true;
        auto equal = field.find('=');
        auto key = decoded(first(field, equal), true);
        if (equal == field.npos) field = {};
        else field.remove_prefix(equal + 1);
        auto value = decoded(field, true);
        if (!key || !value) return false;
        request->query[request->queryCount++] = {key, value};
        return true;
    });
}

bool validPort(std::string_view suffix) {
    if (suffix.empty()) return true;
    if (suffix.front() != ':') return false;
    suffix.remove_prefix(1);
    unsigned port;
    auto [end, error] = std::from_chars(suffix.data(), suffix.data() + suffix.size(), port);
    return error == std::errc{} && end == suffix.data() + suffix.size() && port <= UINT16_MAX;
}

bool validHost(std::string_view authority) {
    if (authority.starts_with('[')) {
        auto end = authority.find(']');
        if (end <= 1 || end > INET6_ADDRSTRLEN || !validPort(authority.substr(end + 1))) return false;
        char literal[INET6_ADDRSTRLEN]{};
        std::memcpy(literal, authority.data() + 1, end - 1);
        in6_addr address;
        return uv_inet_pton(AF_INET6, literal, &address) == 0;
    }
    auto separator = authority.find(':');
    if (separator != authority.npos && !validPort(authority.substr(separator))) return false;
    auto host = first(authority, separator);
    if (host.ends_with('.')) host.remove_suffix(1);
    if (host.size() > 253) return false;
    return split(host, '.', [](std::string_view label) {
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
        return std::ranges::all_of(label, [](unsigned char byte) {
            return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '-';
        });
    });
}

int parseHeaders(const llhttp_t& parser, const RequestParser& parsed) {
    if (parser.http_major != 1 || parser.http_minor > 1) return EPROTO;
    if ((parser.flags & F_CONTENT_LENGTH) && parser.content_length > parsed.maxBodyBytes) return EMSGSIZE;
    auto& request = parsed.request;
    if (parsed.headerCount) request.headers = fieldArray(parsed.headerCount);
    bool host = false, expect = false, upgradeConnection = false, upgradeProtocol = false;
    std::size_t start = 0;
    for (std::size_t index = 0; index < parsed.headerCount; ++index) {
        auto [nameSize, valueSize] = parsed.headers[index];
        std::string_view name{parsed.headerBytes.data() + start, nameSize};
        auto raw = std::string_view{name.data() + nameSize, valueSize};
        auto value = trimField(raw);
        if (!validFieldName(name) || !validFieldValue(value)) return EPROTO;
        if (fieldEqual(name, "Host")) {
            if (host || !validHost(value)) return EPROTO;
            host = true;
        }
        if (fieldEqual(name, "Expect")) expect = true;
        if (parser.http_minor == 1) {
            if (fieldEqual(name, "Connection") && !headerList(value, [&](std::string_view token) {
                upgradeConnection |= fieldEqual(token, "Upgrade");
                return validFieldName(token);
            })) return EPROTO;
            if (fieldEqual(name, "Upgrade") && !headerList(value, [&](std::string_view protocol) {
                upgradeProtocol = true;
                return validUpgradeProtocol(protocol);
            })) return EPROTO;
        }
        storeHeader(request.headers, request.headerCount++, name, raw);
        start += nameSize + valueSize;
    }
    if (parser.http_minor == 1 && !host) return EPROTO;
    if (expect) return unsupportedExpectation;
    const auto upgrade = upgradeConnection && upgradeProtocol;
    if (upgrade && ((parser.flags & F_TRANSFER_ENCODING) ||
        ((parser.flags & F_CONTENT_LENGTH) && parser.content_length != 0))) return EPROTO;
    request.upgradeRequested = upgrade;
    return 0;
}

int parseTrailers(RequestParser& parsed) {
    auto& request = parsed.request;
    if (parsed.trailersBegin != parsed.headerCount) {
        gcWrite(&request);
        request.trailers = fieldArray(parsed.headerCount - parsed.trailersBegin);
        auto start = parsed.trailersOffset;
        for (auto index = parsed.trailersBegin; index < parsed.headerCount; ++index) {
            const auto [nameSize, valueSize] = parsed.headers[index];
            const std::string_view name{parsed.headerBytes.data() + start, nameSize};
            const std::string_view raw{name.data() + nameSize, valueSize};
            if (!validFieldName(name) || !validFieldValue(raw)) return EPROTO;
            if (trailerAllowed(name)) storeHeader(request.trailers, request.trailerCount++, name, raw);
            start += nameSize + valueSize;
        }
    }
    request.trailersComplete.store(true);
    return 0;
}

int setRequestHead(const llhttp_t& parser, const RequestParser& parsed) {
    if (parser.method == HTTP_CONNECT) return EPROTO;
    gcWrite(&parsed.request);
    if (auto status = parseHeaders(parser, parsed)) return status;
    auto& request = parsed.request;
    auto& target = parsed.target;
    if (!target.starts_with('/') || !lyraUtf8Valid(target.data(), target.size()) || !parseTarget(&request, target)) return EPROTO;
    auto method = llhttp_method_name(static_cast<llhttp_method_t>(parser.method));
    request.method = lyraStringFromBytes(method, std::strlen(method));
    request.target = lyraStringFromBytes(target.data(), target.size());
    request.keepAlive = llhttp_should_keep_alive(&parser);
    request.http10 = parser.http_minor == 0;
    return 0;
}

std::string_view reason(int64_t status) {
    switch (status) {
        case 200: return "OK"; case 201: return "Created"; case 202: return "Accepted"; case 204: return "No Content";
        case 206: return "Partial Content"; case 301: return "Moved Permanently"; case 302: return "Found";
        case 303: return "See Other"; case 304: return "Not Modified"; case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect"; case 400: return "Bad Request"; case 401: return "Unauthorized";
        case 403: return "Forbidden"; case 404: return "Not Found"; case 405: return "Method Not Allowed";
        case 408: return "Request Timeout"; case 409: return "Conflict"; case 412: return "Precondition Failed"; case 413: return "Content Too Large";
        case 415: return "Unsupported Media Type"; case 416: return "Range Not Satisfiable"; case 417: return "Expectation Failed";
        case 422: return "Unprocessable Content"; case 429: return "Too Many Requests";
        case 500: return "Internal Server Error"; case 502: return "Bad Gateway"; case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout"; default: return "Response";
    }
}

}

namespace lyraRuntime::http {

std::string_view text(const void* value) { return {lyraStringBytes(value), lyraStringLength(value)}; }

void storeHeader(Field* fields, std::size_t index, std::string_view name, std::string_view value) {
    const auto* savedName = lyraStringFromBytes(name.data(), name.size());
    lyraRuntime::GcNativeRoots roots(savedName);
    const auto* savedValue = lyraStringFromBytes(value.data(), value.size());
    gcWrite(fields + index);
    fields[index] = {savedName, savedValue};
}

int populateRequest(Request& request, std::string_view method, std::string_view target, std::span<const Field> fields) {
    if (fields.size() > maxHeaderFields || target.size() > maxTarget) return EMSGSIZE;
    if (!validFieldName(method) || method == "CONNECT" || !target.starts_with('/') || !lyraUtf8Valid(target.data(), target.size()) ||
        !parseTarget(&request, target)) return EPROTO;
    auto* headers = fieldArray(fields.size());
    bool host = false, expect = false;
    for (std::size_t index = 0; index < fields.size(); ++index) {
        const auto& field = fields[index];
        auto name = text(field.name), value = trimField(text(field.value));
        if (!validFieldName(name) || !validFieldValue(value)) return EPROTO;
        if (fieldEqual(name, "Host")) {
            if (host || !validHost(value)) return EPROTO;
            host = true;
        }
        expect |= fieldEqual(name, "Expect");
        headers[index] = field;
    }
    if (!host) return EPROTO;
    if (expect) return unsupportedExpectation;
    request.method = lyraStringFromBytes(method.data(), method.size());
    request.target = lyraStringFromBytes(target.data(), target.size());
    request.headers = headers;
    request.headerCount = fields.size();
    request.keepAlive = true;
    return 0;
}

RequestParser::RequestParser(Request& message, std::size_t maxBodyBytes, std::size_t maxWireBytes)
    : request(message), maxBodyBytes(maxBodyBytes), maxWireBytes(maxWireBytes) {
    llhttp_init(&parser, HTTP_REQUEST, &parserSettings);
    parser.data = this;
}

int RequestParser::feed(std::string_view bytes) {
    auto code = llhttp_execute(&parser, bytes.data(), bytes.size());
    auto paused = code == HPE_PAUSED && (complete || headersPaused);
    consumed = paused ? static_cast<std::size_t>(llhttp_get_error_pos(&parser) - bytes.data()) : bytes.size();
    total += consumed;
    if (total > maxWireBytes) return EMSGSIZE;
    if (code != HPE_OK && !paused) return error ? error : EPROTO;
    if (complete) {
        if (auto status = parseTrailers(*this)) return status;
        if (!request.streamingBody) {
            gcWrite(&request);
            request.body = lyraStringFromBytes(body.data(), body.size());
        }
    }
    return 0;
}

void RequestParser::resumeBody() {
    if (!headersPaused) return;
    llhttp_resume(&parser);
    headersPaused = false;
}

}

extern "C" int64_t lyraHttpRequestStatus(const Request* req) { return req->status; }
extern "C" const void* lyraHttpMethod(const Request* req) { return req->method; }
extern "C" const void* lyraHttpTarget(const Request* req) { return req->target; }
extern "C" const void* lyraHttpBody(const Request* req) { return req->body; }
extern "C" uint8_t lyraHttpBodyStreaming(const Request* req) { return req->streamingBody; }
extern "C" uint8_t lyraHttpUpgradeRequested(const Request* req, const void* protocol) { return offersUpgrade(*req, text(protocol)); }
extern "C" int64_t lyraHttpQueryCount(const Request* req) { return req->queryCount; }
extern "C" const void* lyraHttpQueryName(const Request* req, int64_t index) { return req->query[index].name; }
extern "C" const void* lyraHttpQueryValue(const Request* req, int64_t index) { return req->query[index].value; }
extern "C" int64_t lyraHttpHeaderCount(const Request* req) { return req->headerCount; }
extern "C" uint8_t lyraHttpHeaderMatches(const Request* req, int64_t index, const void* name) {
    return fieldEqual(text(req->headers[index].name), text(name));
}
extern "C" const void* lyraHttpHeaderValue(const Request* req, int64_t index) { return req->headers[index].value; }
extern "C" const void* lyraHttpHeaderName(const Request* req, int64_t index) { return req->headers[index].name; }
extern "C" int64_t lyraHttpRequestTrailerCount(const Request* req) {
    return req->trailersComplete.load() ? static_cast<int64_t>(req->trailerCount) : -1;
}
extern "C" const void* lyraHttpRequestTrailerName(const Request* req, int64_t index) { return req->trailers[index].name; }
extern "C" const void* lyraHttpRequestTrailerValue(const Request* req, int64_t index) { return req->trailers[index].value; }
extern "C" uint8_t lyraHttpHeaderNameEqual(const void* left, const void* right) { return fieldEqual(text(left), text(right)); }
extern "C" const void* lyraHttpCookie(const Request* req, const void* name) {
    auto key = text(name);
    for (std::size_t index = 0; index < req->headerCount; ++index) {
        auto& field = req->headers[index];
        if (!fieldEqual(text(field.name), "Cookie")) continue;
        const void* found = nullptr;
        split(text(field.value), ';', [&](std::string_view item) {
            auto equal = item.find('=');
            if (equal == item.npos || trimField(first(item, equal)) != key || key.empty()) return true;
            auto value = trimField(item.substr(equal + 1));
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
            if (lyraUtf8Valid(value.data(), value.size())) found = lyraStringFromBytes(value.data(), value.size());
            return false;
        });
        if (found) return found;
    }
    return nullptr;
}
extern "C" const void* lyraHttpCookieValue(const void* value) { return value; }
extern "C" PathInteger* lyraHttpParseInt(const void* value) {
    auto input = text(value);
    auto* integer = ::new (lyraGcAllocAtomic(sizeof(PathInteger))) PathInteger{};
    auto [end, error] = std::from_chars(input.data(), input.data() + input.size(), integer->value);
    integer->valid = error == std::errc{} && end == input.data() + input.size();
    return integer;
}
extern "C" uint8_t lyraHttpIntegerValid(const PathInteger* parsed) { return parsed->valid; }
extern "C" int64_t lyraHttpIntegerValue(const PathInteger* parsed) { return parsed->value; }
extern "C" const ResponseFields* lyraHttpResponseHeaders(int64_t count, uint8_t announcesTrailers) {
    if (count < 0 || count > static_cast<int64_t>(maxHeaderFields)) return nullptr;
    static constexpr ResponseFields empty{};
    if (!count && !announcesTrailers) {
        lyraGcImmortal(&empty);
        return &empty;
    }
    auto* fields = count ? fieldArray(count) : nullptr;
    lyraRuntime::GcNativeRoots roots(fields);
    return ::new (lyraGcAllocTyped<ResponseFields, offsetof(ResponseFields, fields), offsetof(ResponseFields, trailerNames)>())
        ResponseFields{fields, static_cast<std::size_t>(count), 0};
}

extern "C" int64_t lyraHttpResponseHeaderSet(ResponseFields* headers, int64_t index, const void* fieldName, const void* fieldValue) {
    auto name = text(fieldName);
    auto value = text(fieldValue);
    constexpr std::array reserved{"Connection", "Content-Length", "Content-Type", "Transfer-Encoding", "Keep-Alive",
        "Upgrade", "Trailer", "TE", "Proxy-Connection"};
    if (!validFieldName(name) || !validFieldValue(value) ||
        std::ranges::any_of(reserved, [&](auto header) { return fieldEqual(name, header); })) return EINVAL;
    auto remaining = maxHeaderBytes - headers->wireSize;
    constexpr std::size_t delimiters = 4;
    if (remaining < delimiters || name.size() > remaining - delimiters || value.size() > remaining - delimiters - name.size()) return EMSGSIZE;
    headers->wireSize += name.size() + value.size() + delimiters;
    gcWrite(headers->fields + index);
    headers->fields[index] = {fieldName, fieldValue};
    return 0;
}

extern "C" int64_t lyraHttpResponseTrailerNames(ResponseFields* headers, const void* names) {
    const auto value = text(names);
    constexpr std::size_t overhead = sizeof("Trailer: \r\n") - 1;
    if (headers->wireSize + overhead > maxHeaderBytes || value.size() > maxHeaderBytes - headers->wireSize - overhead) return EMSGSIZE;
    if (value.empty() || !split(value, ',', [](std::string_view item) {
        const auto name = trimField(item);
        return validFieldName(name) && trailerAllowed(name);
    })) return EINVAL;
    gcWrite(headers);
    headers->trailerNames = names;
    headers->wireSize += value.size() + overhead;
    return 0;
}

int lyraRuntime::http::validateResponseTrailers(const Request& request, const ResponseFields* fields) {
    if (!fields || !fields->count) return 0;
    if (!request.responseTrailerNames || request.http10 || text(request.method) == "HEAD" || fields->trailerNames) return EINVAL;
    const auto advertised = text(request.responseTrailerNames);
    for (std::size_t index = 0; index < fields->count; ++index) {
        const auto name = text(fields->fields[index].name);
        if (!trailerAllowed(name) || split(advertised, ',', [&](std::string_view item) { return !fieldEqual(trimField(item), name); })) return EINVAL;
    }
    return 0;
}

void lyraRuntime::http::appendResponseFields(std::string& wire, const ResponseFields& headers) {
    for (std::size_t index = 0; index < headers.count; ++index) {
        const auto& [name, value] = headers.fields[index];
        wire.append(text(name)).append(": ").append(text(value)).append("\r\n");
    }
}

int lyraRuntime::http::formatUpgrade(std::string& wire, const Request& request, const void* protocol, const ResponseFields& fields) {
    const auto selected = text(protocol);
    if (fields.trailerNames || !offersUpgrade(request, selected)) return EINVAL;
    constexpr std::string_view status = "HTTP/1.1 101 Switching Protocols\r\n";
    constexpr std::string_view upgradeFields = "Connection: Upgrade\r\nUpgrade: ";
    constexpr std::size_t overhead = upgradeFields.size() + 2;
    const auto remaining = maxHeaderBytes - fields.wireSize;
    if (fields.count > maxHeaderFields - 2 || remaining < overhead || selected.size() > remaining - overhead) return EMSGSIZE;
    wire.assign(status);
    wire.reserve(status.size() + overhead + selected.size() + fields.wireSize + 2);
    wire.append(upgradeFields).append(selected).append("\r\n");
    appendResponseFields(wire, fields);
    wire.append("\r\n");
    return 0;
}

int lyraRuntime::http::formatResponse(std::string& wire, int64_t status, const void* mediaType, const void* body, const ResponseFields& headers,
    bool keepAlive, bool chunked, bool streaming) {
    auto type = text(mediaType);
    auto length = lyraStringLength(body);
    auto noBody = status == 204 || status == 304;
    if (status < 200 || status > 599 || type.empty() || type.size() > 200 || (!streaming && headers.trailerNames) ||
        ((noBody || status == 205) && (length || streaming)) ||
        !std::ranges::all_of(type, [](unsigned char byte) { return byte >= 0x20 && byte <= 0x7e; })) return EINVAL;
    char number[std::numeric_limits<std::size_t>::digits10 + 1];
    const auto statusEnd = std::to_chars(number, number + sizeof(number), status).ptr;
    wire.assign("HTTP/1.1 ").append(number, statusEnd).append(" ").append(reason(status));
    wire.append("\r\nContent-Type: ").append(type).append("\r\nConnection: ");
    wire.append(keepAlive ? "keep-alive\r\n" : "close\r\n");
    wire.reserve(wire.size() + 40 + headers.wireSize);
    if (chunked) wire.append("Transfer-Encoding: chunked\r\n");
    else if (!streaming && !noBody) {
        const auto lengthEnd = std::to_chars(number, number + sizeof(number), length).ptr;
        wire.append("Content-Length: ").append(number, lengthEnd).append("\r\n");
    }
    if (headers.trailerNames) wire.append("Trailer: ").append(text(headers.trailerNames)).append("\r\n");
    appendResponseFields(wire, headers);
    wire.append("\r\n");
    return 0;
}
