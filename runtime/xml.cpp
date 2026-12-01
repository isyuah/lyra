#include "byte_buffer.h"
#include "managed.h"
#include "strings.h"

#include <expat.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace {

enum Status : int64_t { Ready, End, Malformed, Declaration, Limit, Busy, Closed, Native };
enum Kind : int64_t { ElementStart = 1, ElementEnd, Text, Comment, Instruction };

struct Position { int64_t offset, line, column; };
using Attributes = std::vector<std::pair<std::string, std::string>>;

struct Event {
    Kind kind;
    Position position;
    std::string name;
    std::string text;
    Attributes attributes;
    Attributes namespaces;
};

struct Parser {
    Parser(XML_Parser handle, int64_t depth, int64_t attributes, int64_t events)
        : handle(handle), maxDepth(depth), maxAttributes(attributes), remainingEvents(events) {}
    ~Parser() { if (handle) XML_ParserFree(handle); }

    XML_Parser handle;
    const int64_t maxDepth, maxAttributes;
    int64_t remainingEvents;
    int64_t depth = 0;
    Status status = Ready;
    const char* detail = nullptr;
    std::deque<Event> events;
    Attributes namespaces;

    Position position() const {
        return {std::max<int64_t>(0, XML_GetCurrentByteIndex(handle)),
            static_cast<int64_t>(XML_GetCurrentLineNumber(handle)), static_cast<int64_t>(XML_GetCurrentColumnNumber(handle)) + 1};
    }

    void fail(Status why, const char* message) {
        status = why;
        detail = message;
        XML_StopParser(handle, XML_FALSE);
    }

    Event* event(Kind kind) {
        if (status != Ready) return nullptr;
        if (!remainingEvents) { fail(Limit, "XML event limit exceeded"); return nullptr; }
        --remainingEvents;
        return &events.emplace_back(Event{.kind = kind, .position = position(), .name = {}, .text = {}, .attributes = {}, .namespaces = {}});
    }

    void close() {
        if (handle) XML_ParserFree(handle);
        handle = nullptr;
        std::deque<Event>().swap(events);
        Attributes().swap(namespaces);
        status = Closed;
    }
};

void XMLCALL begin(void* context, const XML_Char* name, const XML_Char** attributes) {
    auto& parser = *static_cast<Parser*>(context);
    if (parser.depth == parser.maxDepth) { parser.fail(Limit, "XML nesting limit exceeded"); return; }
    ++parser.depth;
    auto* event = parser.event(ElementStart);
    if (!event) return;
    event->name = name;
    event->namespaces.swap(parser.namespaces);
    const auto allowed = parser.maxAttributes - event->namespaces.size();
    for (; *attributes; attributes += 2) {
        if (event->attributes.size() == allowed) {
            parser.events.pop_back();
            parser.fail(Limit, "XML attribute limit exceeded");
            return;
        }
        event->attributes.emplace_back(attributes[0], attributes[1]);
    }
}

void XMLCALL end(void* context, const XML_Char* name) {
    auto& parser = *static_cast<Parser*>(context);
    --parser.depth;
    if (auto* event = parser.event(ElementEnd)) event->name = name;
}

void XMLCALL text(void* context, const XML_Char* text, int length) {
    auto& parser = *static_cast<Parser*>(context);
    if (auto* event = parser.event(Text)) event->text.assign(text, length);
}

void XMLCALL comment(void* context, const XML_Char* text) {
    auto& parser = *static_cast<Parser*>(context);
    if (auto* event = parser.event(Comment)) event->text = text;
}

void XMLCALL instruction(void* context, const XML_Char* target, const XML_Char* content) {
    auto& parser = *static_cast<Parser*>(context);
    if (auto* event = parser.event(Instruction)) { event->name = target; event->text = content; }
}

void XMLCALL namespaceStart(void* context, const XML_Char* prefix, const XML_Char* uri) {
    auto& parser = *static_cast<Parser*>(context);
    if (parser.namespaces.size() == static_cast<uint64_t>(parser.maxAttributes)) {
        parser.fail(Limit, "XML namespace declaration limit exceeded");
        return;
    }
    parser.namespaces.emplace_back(prefix ? prefix : "", uri ? uri : "");
}

void XMLCALL doctype(void* context, const XML_Char*, const XML_Char*, const XML_Char*, int) {
    auto& parser = *static_cast<Parser*>(context);
    parser.fail(Declaration, "DOCTYPE declarations are disabled");
}

}

extern "C" Parser* lyraXmlOpen(int64_t depth, int64_t attributes, int64_t events) {
    auto handle = XML_ParserCreateNS(nullptr, '\x1f');
    if (!handle) return nullptr;
    auto* parser = ::new (lyraGcAllocAtomic(sizeof(Parser))) Parser(handle, depth, attributes, events);
    lyraRuntime::GcNativeRoots roots(parser);
    XML_SetUserData(handle, parser);
    XML_SetReturnNSTriplet(handle, 1);
    XML_SetElementHandler(handle, begin, end);
    XML_SetCharacterDataHandler(handle, text);
    XML_SetCommentHandler(handle, comment);
    XML_SetProcessingInstructionHandler(handle, instruction);
    XML_SetNamespaceDeclHandler(handle, namespaceStart, nullptr);
    XML_SetStartDoctypeDeclHandler(handle, doctype);
    XML_SetParamEntityParsing(handle, XML_PARAM_ENTITY_PARSING_NEVER);
    lyraGcFinalizeUnordered(parser, [](void* value, void*) { static_cast<Parser*>(value)->~Parser(); });
    return parser;
}

extern "C" int64_t lyraXmlFeed(Parser* parser, const LyraByteSlice* source, uint8_t final) {
    lyraRuntime::GcNativeRoots roots(parser, source);
    if (parser->status != Ready) return Closed;
    if (!parser->events.empty()) return Busy;
    lyraRuntime::BufferLease input(*source, false);
    if (!input) return Busy;
    if (source->size > std::numeric_limits<int>::max()) return Limit;
    const auto size = static_cast<int>(source->size);
    auto* target = XML_GetBuffer(parser->handle, std::max(1, size));
    if (!target) return Native;
    if (size != 0) std::memcpy(target, input.data(), size);
    const auto result = XML_ParseBuffer(parser->handle, size, final != 0);
    if (result == XML_STATUS_ERROR && parser->status == Ready) {
        parser->status = Malformed;
        parser->detail = XML_ErrorString(XML_GetErrorCode(parser->handle));
    } else if (result == XML_STATUS_OK && final) parser->status = End;
    return Ready;
}

extern "C" int64_t lyraXmlPeek(const Parser* parser) {
    return parser->events.empty() ? -static_cast<int64_t>(parser->status) : parser->events.front().kind;
}

extern "C" void lyraXmlPop(Parser* parser) { parser->events.pop_front(); }

extern "C" int64_t lyraXmlPosition(const Parser* parser, int64_t field) {
    const auto current = parser->events.empty() ? parser->position() : parser->events.front().position;
    return field == 0 ? current.offset : field == 1 ? current.line : current.column;
}

extern "C" const void* lyraXmlDetail(const Parser* parser) {
    lyraRuntime::GcNativeRoots roots(parser);
    auto* detail = parser->detail;
    return lyraStringFromBytes(detail, detail ? std::strlen(detail) : 0);
}

extern "C" int64_t lyraXmlCount(const Parser* parser, int64_t section) {
    const auto& event = parser->events.front();
    return section == 1 ? event.attributes.size() : event.namespaces.size();
}

extern "C" const void* lyraXmlField(const Parser* parser, int64_t section, int64_t index, uint8_t name) {
    lyraRuntime::GcNativeRoots roots(parser);
    const auto& event = parser->events.front();
    if (section == 0) {
        const auto& value = name ? event.name : event.text;
        return lyraStringFromBytes(value.data(), value.size());
    }
    const auto& item = (section == 1 ? event.attributes : event.namespaces)[index];
    const auto& value = name ? item.first : item.second;
    return lyraStringFromBytes(value.data(), value.size());
}

extern "C" void lyraXmlClose(Parser* parser) {
    lyraRuntime::GcNativeRoots roots(parser);
    parser->close();
}
