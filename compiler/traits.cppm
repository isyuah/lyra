module;
#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

export module lyra.traits;
import lyra.check;

export namespace lyra {

struct RequiredMethod {
    std::vector<std::string> labels;
    std::vector<Type> parameters;
    Type result;
    bool asynchronous;
    bool operator==(const RequiredMethod&) const = default;
};

std::optional<ValueOperation> valueConstraint(std::string_view name) {
    if (name == "Eq") return ValueOperation::Equal;
    if (name == "Hash") return ValueOperation::Hash;
    if (name == "Ord") return ValueOperation::Compare;
    return {};
}

std::string_view valueConstraintName(ValueOperation operation) {
    return operation == ValueOperation::Equal ? "Eq" : operation == ValueOperation::Hash ? "Hash" : "Ord";
}

std::string_view valueMethodName(ValueOperation operation) {
    return operation == ValueOperation::Equal ? "equals" : operation == ValueOperation::Hash ? "hashCode" : "compareTo";
}

std::string describeRequirement(const std::string& name, const RequiredMethod& method, const auto& typeName, bool staticMember = false) {
    std::string text = staticMember ? "static fn " : method.asynchronous ? "async fn " : "fn ";
    text += name + '(';
    for (std::size_t index = 0; index < method.parameters.size(); ++index) {
        if (index) text += ", ";
        text += method.labels[index] + ": " + typeName(method.parameters[index]);
    }
    return text + "): " + typeName(method.result);
}

class StructuralContracts {
    std::map<std::string, const Trait*> traits;
    std::map<std::size_t, std::vector<std::string>> variables;

public:
    void declare(const Trait& trait, const Source& source) {
        if (valueConstraint(trait.name.text)) throw at(source, trait.name.span, "LYN0002", "trait 名称是内置值能力：" + trait.name.text);
        if (!traits.emplace(trait.name.text, &trait).second) throw at(source, trait.name.span, "LYN0002", "结构约束重复：" + trait.name.text);
        std::set<std::string> associated;
        std::set<std::pair<std::string, bool>> methods;
        for (const auto& type : trait.associated)
            if (!associated.insert(type.text).second) throw at(source, type.span, "LYN0002", "关联类型重复：" + type.text);
        for (const auto& method : trait.methods) {
            if (!methods.emplace(method.name.text, method.staticMember).second) throw at(source, method.name.span, "LYN0002", "约束方法重复：" + method.name.text);
            std::set<std::string> parameters;
            for (const auto& parameter : method.parameters)
                if (!parameters.insert(parameter.name.text).second) throw at(source, parameter.name.span, "LYN0002", "约束方法形参重复：" + parameter.name.text);
        }
    }

    void bind(Type variable, const Identifier& bound, const Source& source) {
        if (!valueConstraint(bound.text) && !traits.contains(bound.text))
            throw missingName(source, bound.span, "LYG0005", "找不到结构约束 trait：" + bound.text, MissingNameKind::Constraint, bound.text);
        auto& constraints = variables[variable.id];
        if (std::ranges::find(constraints, bound.text) != constraints.end())
            throw at(source, bound.span, "LYN0002", "结构约束重复：" + bound.text);
        constraints.push_back(bound.text);
    }

    const Trait& declaration(const std::string& name) const { return *traits.at(name); }

    std::span<const std::string> constraints(Type variable) const {
        if (variable.kind != Type::Variable) return {};
        auto found = variables.find(variable.id);
        return found == variables.end() ? std::span<const std::string>{} : found->second;
    }
};
}
