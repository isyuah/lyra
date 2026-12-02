#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <llhttp.h>
#include <span>
#include <string>
#include <string_view>

#include "net.h"
#include "managed.h"

struct LyraTask;

namespace lyraRuntime::http {

struct Endpoint;
struct Connection;
struct Reactor;
struct Request;
struct RoutePattern;
struct Wire;
struct Field { const void* name; const void* value; };
struct RequestPath { const void** segments; std::size_t count; };
struct PeerAddress { const void* host; int64_t port, scope; };
struct ResponseFields { Field* fields; std::size_t count; std::size_t wireSize; const void* trailerNames{}; };

enum class Delivery { Pending, Offered, Claimed, Closing, Closed };
enum class RequestCapacity { Short, StartingLong, Long };

struct Session {
    Endpoint* endpoint{};
    Reactor* reactor{};
    Connection* connection{};
    Request* request{};
    Wire* wire{};
    const PeerAddress* peer{};
    net::Socket socket{net::invalidSocket};
    bool overload{};
    bool incoming{}; // Owned by the connection reactor after accept.
    int ingressError{};
    int64_t acceptedAt{};
};

struct Request {
    Session* session{};
    Connection* connection{};
    std::atomic<Delivery> delivery{Delivery::Pending};
    std::atomic<bool> peerLost{};
    std::atomic<LyraTask*> servingScope{};
    int64_t offerExpires{};
    bool keepAlive{};
    bool http10{};
    bool streamingBody{};
    bool upgradeRequested{};
    int status{};
    int bodyError{};
    const void* method{};
    const void* target{};
    const void* body{};
    RequestPath path{};
    Field* query{};
    std::size_t queryCount{};
    std::atomic<const RoutePattern*> route{};
    Field* headers{};
    std::size_t headerCount{};
    Field* trailers{};
    std::size_t trailerCount{};
    std::atomic<bool> trailersComplete{};
    const void* responseTrailerNames{};
    int32_t streamId{};
    RequestCapacity capacity{RequestCapacity::Short}; // Owned by the connection's reactor.
};

inline Field* fieldArray(std::size_t count) {
    return lyraGcAllocTyped<Field, offsetof(Field, name), offsetof(Field, value)>(count);
}

inline Request* requestStorage() {
    return lyraGcAllocTyped<Request, offsetof(Request, session), offsetof(Request, servingScope), offsetof(Request, method),
        offsetof(Request, target), offsetof(Request, body), offsetof(Request, path) + offsetof(RequestPath, segments), offsetof(Request, query),
        offsetof(Request, route), offsetof(Request, headers), offsetof(Request, trailers), offsetof(Request, responseTrailerNames)>();
}

inline constexpr std::size_t maxHeaderFields = 100;
inline constexpr int unsupportedExpectation = 1000004;

struct RequestParser {
    struct HeaderSpan { std::size_t nameSize{}, valueSize{}; };
    llhttp_t parser{};
    Request& request;
    std::string target, body, headerBytes;
    std::array<HeaderSpan, maxHeaderFields> headers{};
    std::size_t total{}, headerCount{}, consumed{}, maxBodyBytes, maxWireBytes, bodyBytes{};
    std::size_t trailersBegin{}, trailersOffset{};
    int error{};
    bool headersPaused{}, complete{};

    explicit RequestParser(Request&, std::size_t maxBodyBytes, std::size_t maxWireBytes);
    int feed(std::string_view bytes);
    void resumeBody();
    RequestParser(const RequestParser&) = delete;
};

std::string_view text(const void* value);
void storeHeader(Field*, std::size_t, std::string_view name, std::string_view value);
int populateRequest(Request&, std::string_view method, std::string_view target, std::span<const Field> fields);
int validateResponseTrailers(const Request&, const ResponseFields*);
void appendResponseFields(std::string& wire, const ResponseFields& fields);
int formatResponse(std::string& wire, int64_t status, const void* type, const void* body, const ResponseFields& headers,
    bool keepAlive, bool chunked, bool streaming = false);
int formatUpgrade(std::string& wire, const Request& request, const void* protocol, const ResponseFields& fields);

}
