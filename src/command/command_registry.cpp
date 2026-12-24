#include "command/command_registry.hpp"

#include <algorithm>
#include <utility>

namespace usd_vk {

bool CommandRegistry::registerCommand(CommandDescriptor descriptor, CommandFactory factory) {
    if (descriptor.id.empty() || !factory) {
        return false;
    }
    if (m_entries.find(descriptor.id) != m_entries.end()) {
        return false;
    }
    std::string key = descriptor.id;
    m_entries.emplace(std::move(key), Entry{std::move(descriptor), std::move(factory)});
    return true;
}

bool CommandRegistry::unregisterCommand(std::string_view id) {
    const auto it = m_entries.find(id);
    if (it == m_entries.end()) {
        return false;
    }
    m_entries.erase(it);
    return true;
}

void CommandRegistry::clear() {
    m_entries.clear();
}

bool CommandRegistry::hasCommand(std::string_view id) const noexcept {
    return m_entries.find(id) != m_entries.end();
}

const CommandDescriptor* CommandRegistry::findDescriptor(std::string_view id) const noexcept {
    const auto it = m_entries.find(id);
    return (it != m_entries.end()) ? &it->second.descriptor : nullptr;
}

std::vector<CommandDescriptor> CommandRegistry::listCommands() const {
    std::vector<CommandDescriptor> result;
    result.reserve(m_entries.size());
    for (const auto& [key, entry] : m_entries) {
        (void)key;
        result.push_back(entry.descriptor);
    }
    std::ranges::sort(result, [](const CommandDescriptor& a, const CommandDescriptor& b) {
        return a.id < b.id;
    });
    return result;
}

CommandResult CommandRegistry::validateArgs(std::string_view id, const CommandArgs& args) const {
    const auto it = m_entries.find(id);
    if (it == m_entries.end()) {
        return CommandResult::failure("Unknown command: " + std::string(id));
    }
    return validateAgainstDescriptor(it->second.descriptor, args);
}

std::unique_ptr<ICommand> CommandRegistry::create(std::string_view id, const CommandArgs& args) const {
    const auto it = m_entries.find(id);
    if (it == m_entries.end()) {
        return nullptr;
    }
    const CommandResult validation = validateAgainstDescriptor(it->second.descriptor, args);
    if (!validation.ok) {
        return nullptr;
    }
    const CommandArgs effectiveArgs = applyDefaults(it->second.descriptor, args);
    return it->second.factory(effectiveArgs);
}

CommandResult CommandRegistry::invoke(std::string_view id,
                                      const CommandArgs& args,
                                      CommandHistory* history) const {
    const auto it = m_entries.find(id);
    if (it == m_entries.end()) {
        return CommandResult::failure("Unknown command: " + std::string(id));
    }
    const CommandResult validation = validateAgainstDescriptor(it->second.descriptor, args);
    if (!validation.ok) {
        return validation;
    }

    const CommandArgs effectiveArgs = applyDefaults(it->second.descriptor, args);
    std::unique_ptr<ICommand> cmd = it->second.factory(effectiveArgs);
    if (!cmd) {
        return CommandResult::failure("Command factory returned null for: " + std::string(id));
    }

    if (history != nullptr) {
        return history->execute(std::move(cmd));
    }
    return cmd->execute();
}

CommandResult CommandRegistry::validateAgainstDescriptor(const CommandDescriptor& desc,
                                                         const CommandArgs& args) {
    for (const CommandParamSchema& param : desc.params) {
        const auto it = args.find(param.name);
        if (it == args.end()) {
            if (param.required) {
                return CommandResult::failure(
                    "Missing required argument '" + param.name + "' for command '" + desc.id + "'");
            }
            continue;
        }

        const CommandValue& val = it->second;
        if (val.isNull()) {
            if (param.required && param.type != CommandValueType::Null) {
                return CommandResult::failure(
                    "Required argument '" + param.name + "' for command '" + desc.id + "' cannot be null");
            }
            continue;
        }

        const CommandValueType actualType = val.type();
        const bool typeMatches =
            (actualType == param.type) ||
            (param.type == CommandValueType::Double && actualType == CommandValueType::Int64);

        if (!typeMatches) {
            return CommandResult::failure(
                "Argument '" + param.name + "' for command '" + desc.id + "' expects " +
                std::string(commandValueTypeToString(param.type)) + ", got " +
                std::string(commandValueTypeToString(actualType)));
        }
    }
    return CommandResult::noOp();
}

CommandArgs CommandRegistry::applyDefaults(const CommandDescriptor& desc, const CommandArgs& args) {
    CommandArgs merged = args;
    for (const CommandParamSchema& param : desc.params) {
        if (param.defaultValue.isNull()) {
            continue;
        }
        const auto it = merged.find(param.name);
        if (it == merged.end() || it->second.isNull()) {
            merged[param.name] = param.defaultValue;
        }
    }
    return merged;
}

} // namespace usd_vk
