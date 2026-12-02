#include "http_protocol.h"
#include "strings.h"

#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#include <lyra/http_route.hpp>

namespace lyraRuntime::http {

struct RoutePattern {
    struct Segment { const void* value; bool parameter; };
    Segment* segments{};
    std::size_t count{};
    const void* rest{};
    const void* method{};
    const void* path{};
    const void* origin{};
    const void* name{};
};

}

namespace {

using namespace lyraRuntime::http;

constexpr auto noNode = std::numeric_limits<std::size_t>::max();
constexpr int64_t noRoute = -1;
constexpr int64_t methodNotAllowed = -2;
constexpr auto methodSlots = std::numeric_limits<uint64_t>::digits;

#define LYRA_HTTP_METHOD(number, identifier, spelling) static_assert(number < methodSlots);
HTTP_METHOD_MAP(LYRA_HTTP_METHOD)
#undef LYRA_HTTP_METHOD

int methodId(std::string_view name) {
    if (name == "CONNECT") return -1;
#define LYRA_HTTP_METHOD(number, identifier, spelling) if (name == #spelling) return number;
    HTTP_METHOD_MAP(LYRA_HTTP_METHOD)
#undef LYRA_HTTP_METHOD
    return -1;
}

uint64_t methodBit(int method) { return uint64_t{1} << method; }

template<class String>
struct LiteralEdge { std::size_t parent; String value; };

struct LiteralHash {
    using is_transparent = void;
    template<class String>
    std::size_t operator()(const LiteralEdge<String>& edge) const {
        return std::hash<std::string_view>{}(edge.value) ^ (edge.parent * 0x9e3779b9U);
    }
};

struct LiteralEqual {
    using is_transparent = void;
    template<class Left, class Right>
    bool operator()(const LiteralEdge<Left>& left, const LiteralEdge<Right>& right) const {
        return left.parent == right.parent && left.value == right.value;
    }
};

struct RouteNode {
    std::size_t parent = noNode;
    std::size_t parameter = noNode;
    std::size_t exact = noNode;
    std::size_t rest = noNode;
    uint64_t methods{};
    std::size_t minSegments = noNode;
    std::size_t maxSegments{};
};

class RouteIndex {
public:
    RouteIndex() : nodes(1) {}

    std::size_t size() const { return bindings.size(); }

    int64_t get(int method, const RoutePattern& pattern) const {
        std::size_t current = 0;
        for (const auto& part : std::span(pattern.segments, pattern.count)) {
            current = part.parameter ? nodes[current].parameter : literal(current, text(part.value));
            if (current == noNode) return noRoute;
        }
        const auto& node = nodes[current];
        return route(pattern.rest ? node.rest : node.exact, method);
    }

    void add(int method, const RoutePattern& pattern) {
        const auto minimum = pattern.count + (pattern.rest ? 1 : 0);
        const auto maximum = pattern.rest ? noNode : minimum;
        auto include = [&](RouteNode& node) {
            node.methods |= methodBit(method);
            node.minSegments = std::min(node.minSegments, minimum);
            node.maxSegments = std::max(node.maxSegments, maximum);
        };
        std::size_t current = 0;
        for (const auto& part : std::span(pattern.segments, pattern.count)) {
            include(nodes[current]);
            current = extend(current, part);
        }
        auto& node = nodes[current];
        include(node);
        auto& end = pattern.rest ? node.rest : node.exact;
        bindings.push_back({method, end});
        end = bindings.size() - 1;
    }

    int64_t match(const Request& request) const {
        const auto method = methodId(text(request.method));
        if (method < 0) return noRoute;
        const auto found = find(request.path, method);
        if (found == noRoute && method == HTTP_HEAD) return find(request.path, HTTP_GET);
        return found;
    }

    bool hasPath(const RequestPath& path) const {
        return walk(path, ~uint64_t{0}, [](std::size_t) { return true; });
    }

    std::string allow(const RequestPath& path) const {
        std::array<int64_t, methodSlots> first;
        first.fill(noRoute);
        auto record = [&](int method, int64_t route) {
            auto& previous = first[method];
            if (previous == noRoute || route < previous) previous = route;
        };
        walk(path, ~uint64_t{0}, [&](std::size_t binding) {
            for (; binding != noNode; binding = bindings[binding].next) record(bindings[binding].method, binding);
            return false;
        });
        if (first[HTTP_GET] != noRoute) record(HTTP_HEAD, first[HTTP_GET]);

        // The first matching registration fixes each method's place in Allow. A GET contributes HEAD immediately after it.
        static_assert(HTTP_GET < HTTP_HEAD);
        std::array<std::pair<int64_t, int>, methodSlots> ordered;
        std::size_t count = 0;
        for (int method = 0; method < methodSlots; ++method) {
            if (first[method] != noRoute) ordered[count++] = {first[method], method};
        }
        std::ranges::sort(std::span(ordered.data(), count));
        std::string result;
        for (const auto& [_, method] : std::span(ordered.data(), count)) {
            if (!result.empty()) result += ", ";
            result += llhttp_method_name(static_cast<llhttp_method_t>(method));
        }
        return result;
    }

private:
    struct Binding { int method; std::size_t next; };
    std::vector<RouteNode> nodes;
    std::vector<Binding> bindings;
    std::unordered_map<LiteralEdge<std::string>, std::size_t, LiteralHash, LiteralEqual> literals;

    std::size_t literal(std::size_t parent, std::string_view value) const {
        const auto entry = literals.find(LiteralEdge{parent, value});
        return entry == literals.end() ? noNode : entry->second;
    }

    std::size_t extend(std::size_t parent, const RoutePattern::Segment& part) {
        const auto next = nodes.size();
        if (part.parameter) {
            auto& parameter = nodes[parent].parameter;
            if (parameter != noNode) return parameter;
            parameter = next;
        } else {
            const auto segment = text(part.value);
            if (auto previous = literal(parent, segment); previous != noNode) return previous;
            literals.emplace(LiteralEdge{parent, std::string(segment)}, next);
        }
        nodes.emplace_back(RouteNode{.parent = parent});
        return next;
    }

    int64_t route(std::size_t binding, int method) const {
        for (; binding != noNode; binding = bindings[binding].next) {
            if (bindings[binding].method == method) return static_cast<int64_t>(binding);
        }
        return noRoute;
    }

    bool canMatch(std::size_t index, uint64_t methods, std::size_t length) const {
        if (index == noNode) return false;
        const auto& node = nodes[index];
        return (node.methods & methods) && node.minSegments <= length && length <= node.maxSegments;
    }

    template<class Visit>
    bool walk(const RequestPath& path, uint64_t methods, Visit visit) const {
        if (!canMatch(0, methods, path.count)) return false;
        enum class Branch { Literal, Parameter, Rest };
        std::size_t current = 0, depth = 0;
        Branch branch = Branch::Literal;
        for (;;) {
            const auto& node = nodes[current];
            if (depth == path.count) {
                if (node.exact != noNode && visit(node.exact)) return true;
            } else {
                const auto value = text(path.segments[depth]);
                if (branch == Branch::Literal) {
                    const auto child = literal(current, value);
                    if (canMatch(child, methods, path.count)) {
                        current = child;
                        ++depth;
                        continue;
                    }
                }
                if (branch != Branch::Rest && !value.empty() && canMatch(node.parameter, methods, path.count)) {
                    current = node.parameter;
                    ++depth;
                    branch = Branch::Literal;
                    continue;
                }
                if (node.rest != noNode && visit(node.rest)) return true;
            }
            if (node.parent == noNode) return false;
            // A literal child returns to the parameter branch. A parameter child returns to the terminal wildcard.
            branch = nodes[node.parent].parameter == current ? Branch::Rest : Branch::Parameter;
            current = node.parent;
            --depth;
        }
    }

    int64_t find(const RequestPath& path, int method) const {
        auto result = noRoute;
        walk(path, methodBit(method), [&](std::size_t binding) {
            result = route(binding, method);
            return result != noRoute;
        });
        return result;
    }
};

struct RouteSnapshot {
    const RouteIndex* index;
    const RoutePattern** patterns;
};

template<class... Args>
RouteIndex* newIndex(Args&&... args) {
    auto* index = ::new (lyraGcAllocAtomic(sizeof(RouteIndex))) RouteIndex(std::forward<Args>(args)...);
    lyraGcFinalizeUnordered(index, [](void* storage, void*) { static_cast<RouteIndex*>(storage)->~RouteIndex(); });
    return index;
}

}

extern "C" int64_t lyraHttpRouteMethodId(const void* method) { return methodId(text(method)); }

extern "C" RoutePattern* lyraHttpRoutePattern(const void* method, const void* path, const void* origin,
                                             const void* name, uint8_t named) {
    lyraRuntime::GcNativeRoots inputs(method, path, origin, name);
    const auto source = text(path);
    if (source.size() > lyra::httpRoute::maxTarget || !source.starts_with('/')) return nullptr;
    auto* pattern = ::new (lyraGcAllocTyped<RoutePattern, offsetof(RoutePattern, segments), offsetof(RoutePattern, rest),
        offsetof(RoutePattern, method), offsetof(RoutePattern, path), offsetof(RoutePattern, origin), offsetof(RoutePattern, name)>())
        RoutePattern{.method = method, .path = path, .origin = origin, .name = named ? name : nullptr};
    lyraRuntime::GcNativeRoots keep(pattern);
    auto* segments = lyraGcAllocTyped<RoutePattern::Segment, offsetof(RoutePattern::Segment, value)>(std::ranges::count(source, '/'));
    lyraRuntime::gcWrite(pattern);
    pattern->segments = segments;
    using lyra::httpRoute::SegmentKind;
    const bool valid = lyra::httpRoute::parse(source, [&](SegmentKind kind, std::string_view value) {
        auto* managed = lyraStringFromBytes(value.data(), value.size());
        if (kind == SegmentKind::Rest) {
            lyraRuntime::gcWrite(pattern);
            pattern->rest = managed;
        } else {
            lyraRuntime::gcWrite(segments + pattern->count);
            segments[pattern->count++] = {managed, kind == SegmentKind::Parameter};
        }
    });
    return valid ? pattern : nullptr;
}

extern "C" RouteIndex* lyraHttpRouteIndexNew() { return newIndex(); }

extern "C" int64_t lyraHttpRouteIndexGet(const RouteIndex* index, int64_t method, const RoutePattern* pattern) {
    return index->get(static_cast<int>(method), *pattern);
}

extern "C" void lyraHttpRouteIndexAdd(RouteIndex* index, int64_t method, const RoutePattern* pattern) {
    index->add(static_cast<int>(method), *pattern);
}

extern "C" RouteSnapshot* lyraHttpRouteFreeze(const RouteIndex* index) {
    lyraRuntime::GcNativeRoots keep(index);
    auto* frozen = newIndex(*index);
    lyraRuntime::GcNativeRoots keepFrozen(frozen);
    auto** patterns = frozen->size() ? lyraGcAllocRefs<const RoutePattern*>(frozen->size()) : nullptr;
    lyraRuntime::GcNativeRoots keepPatterns(patterns);
    return ::new (lyraGcAllocTyped<RouteSnapshot, offsetof(RouteSnapshot, index), offsetof(RouteSnapshot, patterns)>())
        RouteSnapshot{frozen, patterns};
}

extern "C" void lyraHttpRouteSnapshotSet(RouteSnapshot* snapshot, int64_t route, const RoutePattern* pattern) {
    lyraRuntime::gcWrite(snapshot->patterns + route);
    snapshot->patterns[route] = pattern;
}

extern "C" int64_t lyraHttpRouteDispatch(const RouteSnapshot* snapshot, Request* request) {
    const auto route = snapshot->index->match(*request);
    if (route >= 0) {
        lyraRuntime::gcWrite(request);
        request->route.store(snapshot->patterns[route]);
        return route;
    }
    request->route.store(nullptr);
    return snapshot->index->hasPath(request->path) ? methodNotAllowed : noRoute;
}

extern "C" const void* lyraHttpRouteAllow(const RouteSnapshot* snapshot, const Request* request) {
    const auto value = snapshot->index->allow(request->path);
    return lyraStringFromBytes(value.data(), value.size());
}

extern "C" const RoutePattern* lyraHttpMatchedRoute(const Request* request) { return request->route.load(); }
extern "C" const void* lyraHttpRouteMethod(const RoutePattern* route) { return route->method; }
extern "C" const void* lyraHttpRoutePath(const RoutePattern* route) { return route->path; }
extern "C" const void* lyraHttpRouteOrigin(const RoutePattern* route) { return route->origin; }
extern "C" uint8_t lyraHttpRouteHasName(const RoutePattern* route) { return route->name != nullptr; }
extern "C" const void* lyraHttpRouteName(const RoutePattern* route) { return route->name; }

extern "C" int64_t lyraHttpPathIndex(const Request* request, const void* name) {
    if (auto* route = request->route.load()) for (std::size_t index = 0; index < route->count; ++index) {
        const auto& part = route->segments[index];
        if (part.parameter && lyraStringEqual(part.value, name)) return static_cast<int64_t>(index);
    }
    return -1;
}

extern "C" int64_t lyraHttpPathRestIndex(const Request* request, const void* name) {
    const auto* route = request->route.load();
    return route && route->rest && lyraStringEqual(route->rest, name) ? static_cast<int64_t>(route->count) : -1;
}

extern "C" int64_t lyraHttpPathCount(const Request* request) { return request->path.count; }
extern "C" const void* lyraHttpPathValue(const Request* request, int64_t index) { return request->path.segments[index]; }
