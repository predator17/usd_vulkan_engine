#pragma once

#include "scene/selection.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace usd_vk {

/**
 * @brief Safety classification for commands routed through CommandRegistry.
 */
enum class RiskTier : uint8_t {
    ReadOnly = 0,
    ViewportOnly = 1,
    SessionMutate = 2,
    DiskWrite = 3,
    ExternalNetwork = 4
};

[[nodiscard]] constexpr std::string_view riskTierToString(RiskTier tier) noexcept {
    switch (tier) {
        case RiskTier::ReadOnly: return "ReadOnly";
        case RiskTier::ViewportOnly: return "ViewportOnly";
        case RiskTier::SessionMutate: return "SessionMutate";
        case RiskTier::DiskWrite: return "DiskWrite";
        case RiskTier::ExternalNetwork: return "ExternalNetwork";
    }
    return "SessionMutate";
}

/**
 * @brief Runtime value tag corresponding to CommandValue::Storage alternatives.
 */
enum class CommandValueType : uint8_t {
    Null = 0,
    Bool = 1,
    Int64 = 2,
    Double = 3,
    String = 4,
    StringList = 5,
    SelectionItems = 6
};

[[nodiscard]] constexpr std::string_view commandValueTypeToString(CommandValueType type) noexcept {
    switch (type) {
        case CommandValueType::Null: return "null";
        case CommandValueType::Bool: return "bool";
        case CommandValueType::Int64: return "int64";
        case CommandValueType::Double: return "double";
        case CommandValueType::String: return "string";
        case CommandValueType::StringList: return "string[]";
        case CommandValueType::SelectionItems: return "SelectionItem[]";
    }
    return "null";
}

/**
 * @brief Zero-dependency typed argument/payload value for CommandRegistry.
 */
struct CommandValue {
    using Storage = std::variant<
        std::monostate,
        bool,
        int64_t,
        double,
        std::string,
        std::vector<std::string>,
        std::vector<SelectionItem>>;

    Storage value{std::monostate{}};

    CommandValue() = default;
    CommandValue(std::monostate) noexcept : value(std::monostate{}) {}
    CommandValue(bool v) noexcept : value(v) {}
    CommandValue(int32_t v) noexcept : value(static_cast<int64_t>(v)) {}
    CommandValue(uint32_t v) noexcept : value(static_cast<int64_t>(v)) {}
    CommandValue(int64_t v) noexcept : value(v) {}
    CommandValue(float v) noexcept : value(static_cast<double>(v)) {}
    CommandValue(double v) noexcept : value(v) {}
    CommandValue(const char* v) : value(std::string(v ? v : "")) {}
    CommandValue(std::string_view v) : value(std::string(v)) {}
    CommandValue(std::string v) noexcept : value(std::move(v)) {}
    CommandValue(std::vector<std::string> v) noexcept : value(std::move(v)) {}
    CommandValue(std::vector<SelectionItem> v) noexcept : value(std::move(v)) {}

    [[nodiscard]] CommandValueType type() const noexcept {
        return static_cast<CommandValueType>(value.index());
    }

    [[nodiscard]] bool isNull() const noexcept {
        return std::holds_alternative<std::monostate>(value);
    }
    [[nodiscard]] bool isBool() const noexcept {
        return std::holds_alternative<bool>(value);
    }
    [[nodiscard]] bool isInt() const noexcept {
        return std::holds_alternative<int64_t>(value);
    }
    [[nodiscard]] bool isDouble() const noexcept {
        return std::holds_alternative<double>(value);
    }
    [[nodiscard]] bool isNumber() const noexcept {
        return isInt() || isDouble();
    }
    [[nodiscard]] bool isString() const noexcept {
        return std::holds_alternative<std::string>(value);
    }
    [[nodiscard]] bool isStringList() const noexcept {
        return std::holds_alternative<std::vector<std::string>>(value);
    }
    [[nodiscard]] bool isSelectionItems() const noexcept {
        return std::holds_alternative<std::vector<SelectionItem>>(value);
    }

    template <typename T>
    [[nodiscard]] const T* getIf() const noexcept {
        return std::get_if<T>(&value);
    }

    [[nodiscard]] std::optional<bool> asBool() const noexcept {
        if (const auto* p = std::get_if<bool>(&value)) {
            return *p;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<int64_t> asInt() const noexcept {
        if (const auto* p = std::get_if<int64_t>(&value)) {
            return *p;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<double> asDouble() const noexcept {
        if (const auto* p = std::get_if<double>(&value)) {
            return *p;
        }
        if (const auto* p = std::get_if<int64_t>(&value)) {
            return static_cast<double>(*p);
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<std::string_view> asString() const noexcept {
        if (const auto* p = std::get_if<std::string>(&value)) {
            return std::string_view(*p);
        }
        return std::nullopt;
    }

    [[nodiscard]] const std::vector<std::string>* asStringList() const noexcept {
        return std::get_if<std::vector<std::string>>(&value);
    }

    [[nodiscard]] const std::vector<SelectionItem>* asSelectionItems() const noexcept {
        return std::get_if<std::vector<SelectionItem>>(&value);
    }

    [[nodiscard]] bool operator==(const CommandValue&) const = default;
};

using CommandArgs = std::unordered_map<std::string, CommandValue>;

[[nodiscard]] inline const CommandValue* findCommandArg(const CommandArgs& args,
                                                        const std::string& key) noexcept {
    const auto it = args.find(key);
    return (it != args.end()) ? &it->second : nullptr;
}

[[nodiscard]] inline bool getCommandArgBool(const CommandArgs& args,
                                            const std::string& key,
                                            bool defaultValue = false) noexcept {
    if (const CommandValue* v = findCommandArg(args, key)) {
        if (const auto b = v->asBool()) {
            return *b;
        }
    }
    return defaultValue;
}

[[nodiscard]] inline int64_t getCommandArgInt(const CommandArgs& args,
                                              const std::string& key,
                                              int64_t defaultValue = 0) noexcept {
    if (const CommandValue* v = findCommandArg(args, key)) {
        if (const auto i = v->asInt()) {
            return *i;
        }
    }
    return defaultValue;
}

[[nodiscard]] inline double getCommandArgDouble(const CommandArgs& args,
                                                const std::string& key,
                                                double defaultValue = 0.0) noexcept {
    if (const CommandValue* v = findCommandArg(args, key)) {
        if (const auto d = v->asDouble()) {
            return *d;
        }
    }
    return defaultValue;
}

[[nodiscard]] inline std::string getCommandArgString(const CommandArgs& args,
                                                     const std::string& key,
                                                     std::string defaultValue = {}) {
    if (const CommandValue* v = findCommandArg(args, key)) {
        if (const auto s = v->asString()) {
            return std::string(*s);
        }
    }
    return defaultValue;
}

[[nodiscard]] inline const std::vector<SelectionItem>* getCommandArgSelectionItems(
    const CommandArgs& args,
    const std::string& key) noexcept {
    if (const CommandValue* v = findCommandArg(args, key)) {
        return v->asSelectionItems();
    }
    return nullptr;
}

/**
 * @brief Parameter schema entry for a registered command.
 */
struct CommandParamSchema {
    std::string name;
    CommandValueType type = CommandValueType::String;
    bool required = false;
    std::string description;
    CommandValue defaultValue;

    [[nodiscard]] bool operator==(const CommandParamSchema&) const = default;
};

/**
 * @brief Metadata descriptor registered alongside a CommandFactory.
 */
struct CommandDescriptor {
    std::string id;
    std::string title;
    std::string description;
    RiskTier riskTier = RiskTier::SessionMutate;
    bool undoable = true;
    std::vector<CommandParamSchema> params;

    [[nodiscard]] bool operator==(const CommandDescriptor&) const = default;
};

/**
 * @brief Outcome returned by command execution, undo, redo, or registry invocation.
 */
struct CommandResult {
    bool ok = true;
    bool changed = true;
    std::string message;
    CommandValue payload;

    [[nodiscard]] static CommandResult success(std::string msg = {},
                                               bool stateChanged = true,
                                               CommandValue data = {}) {
        return CommandResult{true, stateChanged, std::move(msg), std::move(data)};
    }

    [[nodiscard]] static CommandResult noOp(std::string msg = {}, CommandValue data = {}) {
        return CommandResult{true, false, std::move(msg), std::move(data)};
    }

    [[nodiscard]] static CommandResult failure(std::string msg) {
        return CommandResult{false, false, std::move(msg), {}};
    }

    [[nodiscard]] explicit operator bool() const noexcept { return ok; }
};

} // namespace usd_vk
