fn dataImport(name: String, prefix: String, json: Bool): String {
    "import std." + (if json { "json.{" } else { "toml.{" }) + name + " as " + prefix + name + "}\n"
}

fn isType(node: Syntax, name: String): Bool { syntaxKind(node) == "builtin" && syntaxText(node) == name }

fn codecParameters(prefix: String, codecType: String): String {
    var parameters = ""
    var index = 0
    while index < typeParameterCount() {
        if index != 0 { parameters += ", " }
        parameters += prefix + "Type" + index.toString() + ": " + codecType + "<`" + typeParameterName(index) + "`>"
        index += 1
    }
    parameters
}

fn codecArguments(prefix: String): String {
    var arguments = ""
    var index = 0
    while index < typeParameterCount() {
        if index != 0 { arguments += ", " }
        arguments += prefix + "Type" + index.toString()
        index += 1
    }
    arguments
}

fn codecFor(typeNode: Syntax, factory: String, prefix: String, optionMode: String, json: Bool): Syntax {
    val name = syntaxText(typeNode)
    val api = prefix + (if json { "jsonCodec" } else { "tomlCodec" })
    if isType(typeNode, "Option") {
        val inner = syntaxChild(typeNode, 0)
        if !json && optionMode == "nullable" { return syntaxError(typeNode, "TOML has no null for nested options or optional array items; use an explicit representation") }
        if optionMode == "nullable" && isType(inner, "Option") { return syntaxError(typeNode, "JSON array items cannot distinguish nested optional states") }
        val suffix = if optionMode == "tagged" { "Option" } else if optionMode == "field" { "OptionalField" } else { "Nullable" }
        val mode = if optionMode == "field" { "nullable" } else { optionMode }
        return syntaxCall(syntaxCodeAt(typeNode, api + suffix), codecFor(inner, factory, prefix, mode, json))
    }
    if isType(typeNode, "List") { return syntaxCall(syntaxCodeAt(typeNode, api + "List"), codecFor(syntaxChild(typeNode, 0), factory, prefix, if optionMode == "field" { "nullable" } else { optionMode }, json)) }
    if factory != "" { return syntaxCodeAt(typeNode, "`" + factory + "`()") }
    if isType(typeNode, "Result") {
        return syntaxCall(syntaxCodeAt(typeNode, api + "Result"), syntaxArgs(codecFor(syntaxChild(typeNode, 0), "", prefix, "tagged", json), codecFor(syntaxChild(typeNode, 1), "", prefix, "tagged", json)))
    }
    if name == "HashMap" && syntaxKind(typeNode) == "standard" && syntaxTypeModule(typeNode) == "std.collections" {
        if !isType(syntaxChild(typeNode, 0), "String") { return syntaxError(typeNode, "Map keys must be String; use a custom codec") }
        return syntaxCall(syntaxCodeAt(typeNode, api + "StringMap"), codecFor(syntaxChild(typeNode, 1), "", prefix, "tagged", json))
    }
    if !json && syntaxKind(typeNode) == "standard" && syntaxTypeModule(typeNode) == "std.time" {
        if name == "Date" || name == "TimeOfDay" || name == "LocalDateTime" || name == "DateTime" { return syntaxCodeAt(typeNode, api + name + "()") }
    }
    if json && name == "Decimal" && syntaxKind(typeNode) == "standard" && syntaxTypeModule(typeNode) == "std.decimal" {
        return syntaxCodeAt(typeNode, api + "Decimal()")
    }
    if syntaxKind(typeNode) == "parameter" {
        var index = 0
        while index < typeParameterCount() {
            if typeParameterName(index) == name { return syntaxCodeAt(typeNode, prefix + "Type" + index.toString()) }
            index += 1
        }
    }
    if syntaxKind(typeNode) == "builtin" {
        if name == "UInt" { return syntaxCodeAt(typeNode, api + "UInt64()") }
        if name == "Float" { return syntaxCodeAt(typeNode, api + "Float64()") }
        if name == "Int64" && !json { return syntaxCodeAt(typeNode, api + "Int()") }
        if name == "String" || (json && (name == "Char" || name == "Unit")) || name == "Bool" || name == "Float32" || name == "Float64" || name == "Int" || name == "Int8" || name == "Int16" || name == "Int32" || name == "Int64" || name == "UInt8" || name == "UInt16" || name == "UInt32" || name == "UInt64" {
            return syntaxCodeAt(typeNode, api + name + "()")
        }
    }
    if syntaxKind(typeNode) == "named" || syntaxKind(typeNode) == "standard" {
        var arguments = syntaxCode("")
        var index = 0
        while index < syntaxChildCount(typeNode) {
            val argument = codecFor(syntaxChild(typeNode, index), "", prefix, "tagged", json)
            arguments = if index == 0 { argument } else { syntaxArgs(arguments, argument) }
            index += 1
        }
        val method = syntaxCodeAt(typeNode, if json { ".jsonCodec" } else { ".tomlCodec" })
        return syntaxCall(syntaxConcat(syntaxTypeReference(typeNode), method), arguments)
    }
    syntaxError(typeNode, "No codec for " + name + "; supply a custom codec")
}

fn fieldKey(index: Int, attribute: String): String {
    if !fieldHasAttribute(index, attribute) { return fieldName(index) }
    val key = fieldAttributeValue(index, attribute)
    if key == "" { return macroFail(attribute + " on " + fieldName(index) + " requires a non-empty key") }
    if attribute == "tomlName" && macroContains(key, "\0") { return macroFail(attribute + " on " + fieldName(index) + " requires a key without NUL") }
    key
}

fn jsonImports(prefix: String): String {
    dataImport("JsonValue", prefix, true) + dataImport("JsonCodec", prefix, true) + dataImport("JsonMapped", prefix, true) + dataImport("jsonCodec", prefix, true) + dataImport("parseJson", prefix, true) + dataImport("quoteJson", prefix, true) + dataImport("keyPath", prefix, true) + dataImport("checkFields", prefix, true) + dataImport("readTag", prefix, true) + dataImport("readTaggedValue", prefix, true) +
    dataImport("jsonObject", prefix, true) + dataImport("jsonArray", prefix, true) + dataImport("jsonString", prefix, true) + dataImport("jsonCodecDecimal", prefix, true) +
    dataImport("jsonCodecString", prefix, true) + dataImport("jsonCodecChar", prefix, true) + dataImport("jsonCodecBool", prefix, true) + dataImport("jsonCodecUnit", prefix, true) + dataImport("jsonCodecFloat32", prefix, true) + dataImport("jsonCodecFloat64", prefix, true) +
    dataImport("jsonCodecInt", prefix, true) + dataImport("jsonCodecInt8", prefix, true) + dataImport("jsonCodecInt16", prefix, true) + dataImport("jsonCodecInt32", prefix, true) + dataImport("jsonCodecInt64", prefix, true) + dataImport("jsonCodecUInt8", prefix, true) + dataImport("jsonCodecUInt16", prefix, true) + dataImport("jsonCodecUInt32", prefix, true) + dataImport("jsonCodecUInt64", prefix, true) +
    dataImport("jsonCodecList", prefix, true) + dataImport("jsonCodecOptionalField", prefix, true) + dataImport("jsonCodecNullable", prefix, true) + dataImport("jsonCodecOption", prefix, true) + dataImport("jsonCodecResult", prefix, true) + dataImport("jsonCodecStringMap", prefix, true)
}

fn tomlImports(prefix: String): String {
    dataImport("TomlValue", prefix, false) + dataImport("TomlCodec", prefix, false) + dataImport("TomlMapped", prefix, false) + dataImport("tomlCodec", prefix, false) + dataImport("parseToml", prefix, false) + dataImport("quoteToml", prefix, false) + dataImport("fieldPath", prefix, false) + dataImport("tableKey", prefix, false) + dataImport("tableText", prefix, false) + dataImport("checkFields", prefix, false) + dataImport("readTag", prefix, false) + dataImport("readTaggedValue", prefix, false) + dataImport("writeTagged", prefix, false) +
    dataImport("tomlCodecString", prefix, false) + dataImport("tomlCodecBool", prefix, false) + dataImport("tomlCodecFloat32", prefix, false) + dataImport("tomlCodecFloat64", prefix, false) +
    dataImport("tomlCodecDate", prefix, false) + dataImport("tomlCodecTimeOfDay", prefix, false) + dataImport("tomlCodecLocalDateTime", prefix, false) + dataImport("tomlCodecDateTime", prefix, false) +
    dataImport("tomlCodecInt", prefix, false) + dataImport("tomlCodecInt8", prefix, false) + dataImport("tomlCodecInt16", prefix, false) + dataImport("tomlCodecInt32", prefix, false) + dataImport("tomlCodecUInt8", prefix, false) + dataImport("tomlCodecUInt16", prefix, false) + dataImport("tomlCodecUInt32", prefix, false) + dataImport("tomlCodecUInt64", prefix, false) +
    dataImport("tomlCodecList", prefix, false) + dataImport("tomlCodecOptionalField", prefix, false) + dataImport("tomlCodecOption", prefix, false) + dataImport("tomlCodecResult", prefix, false) + dataImport("tomlCodecStringMap", prefix, false)
}

fn wrappers(typeName: String, prefix: String, format: String, parameters: String, codecs: String): String {
    val json = format == "Json"
    val moreParams = if parameters == "" { "" } else { ", " + parameters }
    val more = if codecs == "" { "" } else { ", " + codecs }
    val write = if json { typeName + ".jsonCodec(" + codecs + ").encode(this)" }
                else { typeName + "." + prefix + "Write(this, \"$\", false" + more + ")" }
    val parse = prefix + "parse" + format + "(text)?"
    val read = "(text: String" + moreParams + "): Result<Self,String> { " + typeName + "." + prefix + "Read("
    val tail = ", \"$\"" + more + ") }\n"
    "pub fn to" + format + "(" + parameters + "): String { " + write + " }\n" +
    "pub static fn from" + format + read + parse + tail +
    "pub static fn from" + format + "IgnoringUnknownFields" + read + "(" + parse + ").ignoringUnknownFields()" + tail
}

fn codecFactories(target: String, prefix: String, format: String): String {
    val owner = "`" + target + "`"
    val typeName = owner + typeParameterArguments()
    val json = format == "Json"
    val codec = (if json { "json" } else { "toml" }) + "Codec"
    val codecType = prefix + format + "Codec"
    val mapped = prefix + format + "Mapped"
    val parameters = codecParameters(prefix, codecType)
    val codecs = codecArguments(prefix)
    val more = if codecs == "" { "" } else { ", " + codecs }
    val input = if json { "item, path" } else { "item, path, inline" }
    val writer = "(" + input + ") => { " + typeName + "." + prefix + "Write(" + input + more + ") }"
    val reader = "(node, path) => { " + typeName + "." + prefix + "Read(node, path" + more + ") }"
    val result = "): " + codecType + "<Self> { "
    val factory = "pub static fn " + codec + "("
    val explicit = factory + parameters + result + prefix + codec + "<Self>(" + writer + ", " + reader + ") }\n" + wrappers(typeName, prefix, format, parameters, codecs) + "}\n"
    if typeParameterCount() == 0 { return explicit }
    var constraints = ""
    var defaults = ""
    var index = 0
    while index < typeParameterCount() {
        if index != 0 { constraints += ", "; defaults += ", " }
        val parameter = "`" + typeParameterName(index) + "`"
        constraints += parameter + ": " + mapped
        defaults += parameter + "." + codec + "()"
        index += 1
    }
    explicit + "attached " + owner + "<" + constraints + "> satisfies " + mapped + " {\n" +
        factory + result + typeName + "." + codec + "(" + defaults + ") }\n" + wrappers(typeName, prefix, format, "", defaults) + "}\n"
}

fn openAttachment(target: String, prefix: String, format: String): String {
    val conformance = if typeParameterCount() == 0 { " satisfies " + prefix + format + "Mapped" } else { "" }
    "attached `" + target + "`" + typeParameterArguments() + conformance + " {\n"
}

fn deriveStruct(target: String, prefix: String, format: String): Syntax {
    val json = format == "Json"
    val arguments = typeParameterArguments()
    val typeName = "`" + target + "`" + arguments
    val codecType = prefix + format + "Codec"
    val parameters = codecParameters(prefix, codecType)
    val codecs = codecArguments(prefix)
    val moreParams = if parameters == "" { "" } else { ", " + parameters }
    var encoding = "static fn " + prefix + "Write(value: Self, path: String" + (if json { "" } else { ", inline: Bool" }) + moreParams + "): " +
        (if json { "Result<" + prefix + "JsonValue,String> {\nval output = " + prefix + "jsonObject()\n" } else { "String {\nval entries: List<String> = []\n" })
    var helpers = syntaxCode((if json { jsonImports(prefix) } else { tomlImports(prefix) }) + openAttachment(target, prefix, format))
    var decoding = ""
    var defaults = ""
    var keys = ""
    var seenKeys = "\0"
    var args = ""
    var index = 0
    while index < fieldCount() {
        val name = fieldName(index)
        val defaultKind = fieldDefaultKind(index)
        val slot = "slot" + index.toString()
        val defaultArgs = arguments + "(" + args + ")\n"
        if !fieldPublic(index) {
            val privateField = if json { "private field" } else { "private TOML field" }
            if defaultKind == "required" { return syntaxError(syntaxTarget(), "Cannot construct " + privateField + " without a default: " + name) }
            defaults += "val " + slot + " = " + fieldDefaultFunction(index) + defaultArgs
        } else {
            val field = syntaxChild(syntaxTarget(), index + 1)
            val annotation = syntaxChild(field, 1)
            val typeNode = syntaxResolvedType(annotation)
            val optional = isType(typeNode, "Option")
            var nested = false
            if optional && json {
                val inner = syntaxChild(typeNode, 0)
                if isType(inner, "Option") {
                    nested = true
                    if isType(syntaxChild(inner, 0), "Option") { return syntaxError(field, "JSON cannot distinguish a third optional layer at " + name) }
                    if defaultKind == "expression" { return syntaxError(field, "Nested optional field " + name + " needs a literal None default or a custom JSON mapping") }
                }
            }
            val key = fieldKey(index, if json { "jsonName" } else { "tomlName" })
            val formatName = if json { "JSON" } else { "TOML" }
            val quoted = macroQuote(key)
            if macroContains(seenKeys, "\0" + quoted + "\0") { return syntaxError(syntaxCode(""), "Duplicate " + formatName + " key " + quoted + " at field " + name) }
            seenKeys += quoted + "\0"
            if keys != "" { keys += ", " }
            keys += quoted
            var factory = ""
            val attribute = if json { "jsonCodec" } else { "tomlCodec" }
            if fieldHasAttribute(index, attribute) {
                factory = fieldAttributeValue(index, attribute)
                if factory == "" || macroContains(factory, "`") { return syntaxError(field, attribute + " on " + name + " requires a factory identifier") }
            }
            val originalType = syntaxText(annotation)
            val helper = prefix + "Field" + index.toString()
            val mode = if nested || (optional && !json) { "field" } else { "nullable" }
            val spec = codecFor(typeNode, factory, prefix, mode, json)
            val header = syntaxCodeAt(annotation, "static fn " + helper + "(" + parameters + "): " + codecType + "<" + originalType + "> { ")
            helpers = syntaxConcat(helpers, syntaxConcat(header, syntaxConcat(spec, syntaxCode(" }\n"))))
            val use = typeName + "." + helper + "(" + codecs + ")"
            val member = "value.`" + name + "`"
            val path = if json { "path + " + prefix + "keyPath(" + quoted + ")" } else { prefix + "fieldPath(path, " + quoted + ")" }
            val append = if json { "output.put(" + quoted + ", " + use + ".write(" + member + ", " + path + ")?);" }
                else { "entries.add(" + prefix + "tableKey(" + quoted + ") + \" = \" + " + use + ".write(" + member + ", " + path + ", true))" }
            if optional && defaultKind != "expression" { encoding += "match " + member + " { None => {}, Some(_) => { " + append + " } }\n" }
            else { encoding += append + "\n" }
            val source = "node" + index.toString()
            decoding += "val " + source + " = value.field(" + quoted + ")\n"
            val read = use + ".read(" + source + ", " + path + ")?"
            if defaultKind == "expression" {
                val supplied = "supplied" + index.toString()
                decoding += "val " + supplied + ": Option<" + originalType + "> = if " + source + ".missing() { None } else { Some(" + read + ") }\n"
                defaults += "val " + slot + " = " + supplied + " ?? " + fieldDefaultFunction(index) + defaultArgs
            } else {
                val present = if optional { "if " + source + ".missing() { None } else { " + read + " }" } else { read }
                decoding += "val " + slot + ": " + originalType + " = " + present + "\n"
            }
        }
        if index != 0 { args += ", " }
        args += slot
        index += 1
    }
    val head = "static fn " + prefix + "Read(value: " + prefix + format + "Value, path: String" + moreParams + "): Result<Self,String> {\n" + prefix + "checkFields(value, [" + keys + "], path)?\n"
    val tail = if json { "Ok(output.build())" } else { prefix + "tableText(entries, inline)" }
    syntaxConcat(helpers, syntaxCode(encoding + tail + "\n}\n" + head + decoding + defaults + "Ok(" + typeName + "(" + args + "))\n}\n" + codecFactories(target, prefix, format)))
}

fn deriveEnum(target: String, prefix: String, format: String): Syntax {
    val json = format == "Json"
    val arguments = typeParameterArguments()
    val owner = "`" + target + "`"
    val typeName = owner + arguments
    val codecType = prefix + format + "Codec"
    val parameters = codecParameters(prefix, codecType)
    val codecs = codecArguments(prefix)
    val moreParams = if parameters == "" { "" } else { ", " + parameters }
    val writeParams = if json { ", path: String" } else { ", path: String, inline: Bool" }
    val writeResult = if json { "Result<" + prefix + "JsonValue,String>" } else { "String" }
    var encoding = "static fn " + prefix + "Write(value: Self" + writeParams + moreParams + "): " + writeResult + " {\nmatch value {\n"
    var decoding = "static fn " + prefix + "Read(value: " + prefix + format + "Value, path: String" + moreParams + "): Result<Self,String> {\nmatch " + prefix + "readTag(value, path)? {\n"
    var helpers = syntaxCode((if json { jsonImports(prefix) } else { tomlImports(prefix) }) + openAttachment(target, prefix, format))
    val root = syntaxTarget()
    var index = 1
    while index < syntaxChildCount(root) {
        val entry = syntaxChild(root, index)
        val name = syntaxIdentifier(syntaxChild(entry, 0))
        val member = ".`" + name + "`"
        val tagged = prefix + "jsonObject().put(\"tag\", " + prefix + "jsonString(" + macroQuote(name) + "))"
        val count = syntaxChildCount(entry) - 1
        decoding += macroQuote(name) + " => {\n"
        if count == 0 {
            val written = if json { "Ok(" + tagged + ".build())" } else { prefix + "writeTagged(" + macroQuote(name) + ", None, inline)" }
            encoding += owner + member + " => " + written + ",\n"
            decoding += prefix + "checkFields(value, [\"tag\"], path)?\nOk(" + typeName + member + ")\n},\n"
        } else {
            var slots = ""
            var fields = ""
            decoding += "val payload = " + prefix + "readTaggedValue(value, path)?\nval valuePath = path + \".value\"\n"
            if count > 1 { decoding += "if !payload.isArray() || payload.size() != " + count.toString() + " { return Err(valuePath + \": expected array of " + count.toString() + " items\") }\n" }
            var part = 0
            while part < count {
                val payload = syntaxChild(entry, part + 1)
                val annotation = syntaxChild(payload, syntaxChildCount(payload) - 1)
                val annotationText = syntaxText(annotation)
                val slot = "slot" + part.toString()
                val helper = prefix + "Case" + index.toString() + "_" + part.toString()
                val spec = codecFor(syntaxResolvedType(annotation), "", prefix, "tagged", json)
                val header = syntaxCodeAt(annotation, "static fn " + helper + "(" + parameters + "): " + codecType + "<" + annotationText + "> { ")
                helpers = syntaxConcat(helpers, syntaxConcat(header, syntaxConcat(spec, syntaxCode(" }\n"))))
                val use = typeName + "." + helper + "(" + codecs + ")"
                if part != 0 { slots += ", "; if !json { fields += " + \",\" + " } }
                slots += "`" + slot + "`"
                val pathSuffix = if count == 1 { "" } else { " + " + macroQuote("[" + part.toString() + "]") }
                val itemPath = "path + \".value\"" + pathSuffix
                if json {
                    val item = use + ".write(" + slot + ", " + itemPath + ")?"
                    fields += if count == 1 { item } else { ".add(" + item + ")" }
                } else { fields += use + ".write(" + slot + ", " + itemPath + ", true)" }
                val data = if count == 1 { "payload" } else { "payload.item(" + part.toString() + ")" }
                decoding += "val " + slot + ": " + annotationText + " = " + use + ".read(" + data + ", valuePath" + pathSuffix + ")?\n"
                part += 1
            }
            val encoded = if count == 1 { fields } else if json { prefix + "jsonArray()" + fields + ".build()" } else { "\"[\" + " + fields + " + \"]\"" }
            val written = if json { "Ok(" + tagged + ".put(\"value\", " + encoded + ").build())" }
                else { prefix + "writeTagged(" + macroQuote(name) + ", Some(" + encoded + "), inline)" }
            encoding += owner + member + "(" + slots + ") => " + written + ",\n"
            decoding += "Ok(" + typeName + member + "(" + slots + "))\n},\n"
        }
        index += 1
    }
    decoding += "`tag` => Err(path + \".tag: unknown " + target + " tag \" + " + prefix + "quote" + format + "(tag)),\n}\n}\n"
    syntaxConcat(helpers, syntaxCode(encoding + "}\n}\n" + decoding + codecFactories(target, prefix, format)))
}

/// 为结构体或枚举生成 JSON/TOML 编解码成员。用 `public` 或 `export` 授权公开成员。
fn derive(target: String, argument: String): Syntax {
    if argument != "Json" && argument != "Toml" { return syntaxError(syntaxTarget(), "#derive expects Json or Toml") }
    if targetKind() != "struct" && targetKind() != "enum" { return syntaxError(syntaxTarget(), "#derive(" + argument + ") expects a struct or enum") }
    var names = syntaxText(syntaxTarget())
    var index = 0
    while index < fieldCount() {
        val attribute = if argument == "Json" { "jsonCodec" } else { "tomlCodec" }
        if fieldHasAttribute(index, attribute) { names += "\0" + fieldAttributeValue(index, attribute) }
        index += 1
    }
    var prefix = "__lyra" + argument
    while macroContains(names, prefix) { prefix += "_" }
    if targetKind() == "enum" { deriveEnum(target, prefix, argument) } else { deriveStruct(target, prefix, argument) }
}
