#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <llvm/Support/Error.h>
#include <llvm/Support/JSON.h>

namespace lyra {
namespace metadata {

struct JsonSpan { std::size_t begin, end; };
struct JsonSyntaxError { JsonSpan span; std::string message; };
using JsonPath = std::vector<std::string>;

class JsonObjectParser {
public:
    explicit JsonObjectParser(std::string_view input) : input(input), token(next()) {}
    virtual ~JsonObjectParser() = default;

    llvm::json::Object parse() {
        std::size_t invalidOffset = 0;
        if (!llvm::json::isUTF8(input, &invalidOffset)) {
            fail({invalidOffset, std::min(invalidOffset + 1, input.size())}, "JSON 需要有效的 UTF-8 编码");
        }
        if (input.starts_with("\xef\xbb\xbf")) fail({0, 3}, "JSON 文件不能包含 BOM");
        if (token.kind != '{') fail(token.span, "应为 JSON 对象");
        JsonPath path;
        auto parsed = value(path, 0);
        if (token.kind) fail(token.span, "JSON 对象末尾有多余内容");
        return std::move(*parsed.getAsObject());
    }

protected:
    struct Token { char kind; JsonSpan span; bool closed = true; };

    virtual void beginValue(const JsonPath&) {}
    virtual void beginField(const JsonPath&, const llvm::json::Object&) {}
    virtual void endValue(const JsonPath&, JsonSpan) {}

    Token current() const { return token; }
    std::size_t previousEnd() const { return previous; }
    Token following() const { auto offset = position; return scan(offset); }
    std::string_view text(Token item) const { return input.substr(item.span.begin, item.span.end - item.span.begin); }

private:
    std::string_view input;
    std::size_t position{}, previous{};
    Token token;

    [[noreturn]] static void fail(JsonSpan span, std::string message) {
        throw JsonSyntaxError{span, std::move(message)};
    }

    static bool digit(char ch) { return ch >= '0' && ch <= '9'; }
    static bool letter(char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_'; }

    Token scan(std::size_t& offset) const {
        constexpr std::string_view white = " \t\r\n", symbols = "{}[],:";
        offset = input.find_first_not_of(white, offset);
        if (offset == input.npos) { offset = input.size(); return {0, {offset, offset}}; }
        auto start = offset;
        auto first = input[offset++];
        if (symbols.contains(first)) return {first, {start, offset}};
        if (first == '"') {
            while (offset < input.size()) {
                auto ch = input[offset++];
                if (ch == '"') return {'s', {start, offset}};
                if (ch == '\r' || ch == '\n') { --offset; break; }
                if (ch == '\\' && offset < input.size()) ++offset;
            }
            return {'s', {start, offset}, false};
        }
        if (letter(first)) {
            while (offset < input.size() && (letter(input[offset]) || digit(input[offset]) || input[offset] == '-')) ++offset;
            return {'w', {start, offset}};
        }
        while (offset < input.size() && !white.contains(input[offset]) && !symbols.contains(input[offset]) && input[offset] != '"') ++offset;
        return {'v', {start, offset}};
    }

    Token next() { return scan(position); }
    Token take() { auto result = token; previous = token.span.end; token = next(); return result; }
    void require(char kind, std::string message) { if (token.kind != kind) fail(token.span, std::move(message)); take(); }

    static bool jsonNumber(std::string_view raw) {
        std::size_t offset = 0;
        auto accept = [&](char ch) {
            if (offset == raw.size() || raw[offset] != ch) return false;
            ++offset;
            return true;
        };
        auto digits = [&] {
            auto start = offset;
            while (offset < raw.size() && digit(raw[offset])) ++offset;
            return offset != start;
        };
        accept('-');
        if (!accept('0') && !digits()) return false;
        if (accept('.') && !digits()) return false;
        if (accept('e') || accept('E')) {
            if (!accept('+')) accept('-');
            if (!digits()) return false;
        }
        return offset == raw.size();
    }

    llvm::json::Value scalar(Token item) const {
        auto raw = text(item);
        if (!item.closed) fail(item.span, "JSON 字符串未闭合");
        // LLVM's scalar decoder accepts extra number spellings such as +1 and 01.
        if (item.kind == 'v' && !jsonNumber(raw)) fail(item.span, "无效的 JSON 值");
        auto parsed = llvm::json::parse(raw);
        if (!parsed) fail(item.span, "无效的 JSON 值：" + llvm::toString(parsed.takeError()));
        return std::move(*parsed);
    }

    llvm::json::Value value(JsonPath& path, unsigned depth) {
        if (depth >= 128) fail(token.span, "JSON 嵌套过深");
        beginValue(path);
        auto begin = token.span.begin;
        auto result = [&]() -> llvm::json::Value {
            if (token.kind == '{') {
                take();
                llvm::json::Object object;
                beginField(path, object);
                while (token.kind != '}') {
                    if (token.kind != 's') fail(token.span, "JSON 字段名需要双引号");
                    auto item = take();
                    auto key = scalar(item).getAsString()->str();
                    if (object.get(key)) fail(item.span, "重复的 JSON 字段：" + key);
                    require(':', "JSON 字段名后需要 :");
                    path.push_back(key);
                    object[key] = value(path, depth + 1);
                    path.pop_back();
                    if (token.kind != ',') break;
                    auto comma = take();
                    beginField(path, object);
                    if (token.kind == '}') fail(comma.span, "JSON 对象末尾不能有逗号");
                }
                require('}', "JSON 字段之间需要逗号或 }");
                return object;
            }
            if (token.kind == '[') {
                take();
                llvm::json::Array array;
                while (token.kind != ']') {
                    path.push_back(std::to_string(array.size()));
                    array.push_back(value(path, depth + 1));
                    path.pop_back();
                    if (token.kind != ',') break;
                    auto comma = take();
                    if (token.kind == ']') fail(comma.span, "JSON 数组末尾不能有逗号");
                }
                require(']', "JSON 数组元素之间需要逗号或 ]");
                return array;
            }
            if (token.kind != 's' && token.kind != 'v' && token.kind != 'w') fail(token.span, "需要 JSON 值");
            return scalar(take());
        }();
        endValue(path, {begin, previous});
        return result;
    }
};

}

inline llvm::Expected<llvm::json::Object> parseJsonObject(std::string_view input) {
    try { return metadata::JsonObjectParser(input).parse(); }
    catch (const metadata::JsonSyntaxError& error) {
        return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s", error.message.c_str());
    }
}

}
