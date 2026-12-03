module;
#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

export module lyra.configuration;
import lyra.platform;
import lyra.source;

export namespace lyra {

struct ConfigurationOverride {
    std::string package, key, value;
};

struct ConfigurationOptions {
    const TargetDefinition* target = &nativeTarget;
    bool release{};
    std::vector<ConfigurationOverride> overrides{};
};

struct ConfigurationEnum { std::set<std::string> values; std::string initial; };
using ConfigurationOption = std::variant<bool, ConfigurationEnum>;
using ConfigurationSchema = std::map<std::string, ConfigurationOption, std::less<>>;
using ConfigurationValue = std::variant<bool, std::string>;

struct ConfiguredPackage {
    ConfigurationSchema options;
    std::map<std::string, ConfigurationValue, std::less<>> overrides{};
};

struct Configuration {
    const TargetDefinition* target = &nativeTarget;
    bool release{};
    bool test{};
    const ConfiguredPackage* package{};

    std::string describe() const;
    std::string key() const;
};

struct ConfigurationPredicate {
    enum Kind { Literal, Key, Equal, All, Any, Not } kind;
    Span span;
    std::string key{};
    std::string value{};
    Span valueSpan{};
    std::vector<ConfigurationPredicate> operands{};
};

const TargetDefinition& configurationTarget(std::string_view name);
ConfigurationOverride parseConfigurationOverride(std::string_view text);
bool customConfigurationKey(std::string_view name);
ConfigurationValue configurationOverrideValue(const ConfigurationSchema& schema, const ConfigurationOverride& input);
bool evaluateConfiguration(const ConfigurationPredicate& predicate, const Source& source, const Configuration& context);

}

namespace lyra {
namespace {

using TargetField = const char* TargetDefinition::*;
constexpr std::pair<std::string_view, TargetField> targetKeys[] = {
    {"target_os", &TargetDefinition::os}, {"target_arch", &TargetDefinition::arch},
    {"target_env", &TargetDefinition::environment}, {"target_endian", &TargetDefinition::endian},
    {"target_pointer_width", &TargetDefinition::pointerWidth},
};

TargetField targetKey(std::string_view key) {
    for (auto [name, field] : targetKeys) if (name == key) return field;
    return nullptr;
}

bool letter(char ch) { return ch == '_' || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); }

}

const TargetDefinition& configurationTarget(std::string_view name) {
    if (auto* target = findTarget(name)) return *target;
    throw Diagnostic{"LYC0001", "未知的 Lyra 目标：" + std::string(name)};
}

bool customConfigurationKey(std::string_view name) {
    constexpr std::string_view reserved[] = {"true", "false", "windows", "unix", "profile", "test", "all", "any", "not"};
    return !name.empty() && letter(name.front()) &&
        std::ranges::all_of(name, [](char ch) { return letter(ch) || (ch >= '0' && ch <= '9'); }) &&
        !targetKey(name) && std::ranges::find(reserved, name) == std::end(reserved);
}

ConfigurationOverride parseConfigurationOverride(std::string_view text) {
    auto separator = text.find('=');
    if (separator == text.npos) throw Diagnostic{"LYC0001", "--cfg 需要 key=value 或 package:key=value"};
    auto key = text.substr(0, separator);
    auto colon = key.find(':');
    auto package = colon == key.npos ? std::string_view{} : key.substr(0, colon);
    if (colon != key.npos) key.remove_prefix(colon + 1);
    auto value = text.substr(separator + 1);
    if (colon == 0 || !customConfigurationKey(key) || value.empty())
        throw Diagnostic{"LYC0001", "无效的 cfg 覆写：" + std::string(text)};
    return {std::string(package), std::string(key), std::string(value)};
}

ConfigurationValue configurationOverrideValue(const ConfigurationSchema& schema, const ConfigurationOverride& input) {
    auto option = schema.find(input.key);
    if (option == schema.end()) throw Diagnostic{"LYCFG0001", "包未声明 cfg 键：" + input.key};
    if (auto* values = std::get_if<ConfigurationEnum>(&option->second)) {
        if (values->values.contains(input.value)) return input.value;
    } else {
        if (input.value == "true") return true;
        if (input.value == "false") return false;
    }
    throw Diagnostic{"LYCFG0001", "无效的 cfg 覆写：" + input.key + '=' + input.value};
}

static std::string_view configurationText(const ConfiguredPackage& package, const std::string& key, const ConfigurationOption& option) {
    if (auto input = package.overrides.find(key); input != package.overrides.end()) {
        if (const auto* flag = std::get_if<bool>(&input->second)) return *flag ? "true" : "false";
        return std::get<std::string>(input->second);
    }
    if (const auto* flag = std::get_if<bool>(&option)) return *flag ? "true" : "false";
    return std::get<ConfigurationEnum>(option).initial;
}

std::string Configuration::describe() const {
    auto result = std::string(target->name) + ", profile=" + (release ? "release" : "debug") + ", test=" + (test ? "true" : "false");
    if (package) for (const auto& [key, option] : package->options) {
        result += ", " + key + '=';
        result += configurationText(*package, key, option);
    }
    return result;
}

std::string Configuration::key() const {
    std::string result;
    auto field = [&](std::string_view value) { result += std::to_string(value.size()) + ':'; result.append(value); };
    field(target->name);
    result += release ? 'r' : 'd';
    result += test ? 't' : 'f';
    if (package) for (const auto& [key, option] : package->options) {
        field(key);
        result += std::holds_alternative<bool>(option) ? 'b' : 'e';
        field(configurationText(*package, key, option));
    }
    return result;
}

bool evaluateConfiguration(const ConfigurationPredicate& p, const Source& source, const Configuration& context) {
    using enum ConfigurationPredicate::Kind;
    auto fail = [&](Span span, std::string message) -> bool {
        auto error = at(source, span, "LYCFG0001", std::move(message));
        error.actual = context.describe();
        throw error;
    };
    auto boolean = [&](bool value) { return p.kind == Key ? value : fail(p.valueSpan, "布尔 cfg 键直接写作 " + p.key); };
    auto enumeration = [&] { return p.kind == Equal || fail(p.span, "cfg 键 " + p.key + " 需要字符串值"); };
    auto invalidValue = [&] { return fail(p.valueSpan, "cfg 键 " + p.key + " 不接受值 \"" + p.value + '"'); };
    switch (p.kind) {
        case Literal: return p.key == "true";
        case Not: return !evaluateConfiguration(p.operands.front(), source, context);
        case All: case Any: {
            bool result = p.kind == All;
            for (const auto& child : p.operands) {
                // Validate every operand, including operands after a decisive result.
                auto value = evaluateConfiguration(child, source, context);
                result = p.kind == All ? result && value : result || value;
            }
            return result;
        }
        case Key: case Equal: break;
    }
    if (p.key == "windows") return boolean(std::string_view(context.target->os) == "windows");
    if (p.key == "unix") return boolean(std::string_view(context.target->os) == "linux");
    if (p.key == "test") return boolean(context.test);
    if (p.key == "profile") {
        enumeration();
        if (p.value != "release" && p.value != "debug") return invalidValue();
        return context.release == (p.value == "release");
    }
    if (auto field = targetKey(p.key)) {
        enumeration();
        if (std::ranges::none_of(supportedTargets, [&](const auto& target) { return target.*field == p.value; })) return invalidValue();
        return context.target->*field == p.value;
    }
    if (context.package) {
        const auto& package = *context.package;
        if (auto option = package.options.find(p.key); option != package.options.end()) {
            auto input = package.overrides.find(p.key);
            if (const auto* flag = std::get_if<bool>(&option->second))
                return boolean(input == package.overrides.end() ? *flag : std::get<bool>(input->second));
            enumeration();
            const auto& values = std::get<ConfigurationEnum>(option->second);
            if (!values.values.contains(p.value)) return invalidValue();
            return p.value == (input == package.overrides.end() ? values.initial : std::get<std::string>(input->second));
        }
    }
    return fail({p.span.begin, p.span.begin + p.key.size()}, "未知的 cfg 键：" + p.key);
}

}
