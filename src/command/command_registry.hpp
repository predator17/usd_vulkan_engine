#pragma once

#include "command/command.hpp"
#include "command/command_history.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace usd_vk {

/**
 * @brief Registry mapping canonical command IDs to typed descriptors and command factories.
 *
 * Shared execution bus for viewport input, UI menus, CLI flags, and future AI agents.
 */
class CommandRegistry {
public:
    using CommandFactory = std::function<std::unique_ptr<ICommand>(const CommandArgs&)>;

    CommandRegistry() = default;

    bool registerCommand(CommandDescriptor descriptor, CommandFactory factory);
    bool unregisterCommand(std::string_view id);
    void clear();

    [[nodiscard]] bool hasCommand(std::string_view id) const noexcept;
    [[nodiscard]] const CommandDescriptor* findDescriptor(std::string_view id) const noexcept;
    [[nodiscard]] std::vector<CommandDescriptor> listCommands() const;
    [[nodiscard]] size_t size() const noexcept { return m_entries.size(); }

    [[nodiscard]] CommandResult validateArgs(std::string_view id, const CommandArgs& args) const;

    [[nodiscard]] std::unique_ptr<ICommand> create(std::string_view id,
                                                   const CommandArgs& args = {}) const;

    [[nodiscard]] CommandResult invoke(std::string_view id,
                                       const CommandArgs& args = {},
                                       CommandHistory* history = nullptr) const;

private:
    struct TransparentStringHash {
        using is_transparent = void;
        [[nodiscard]] size_t operator()(std::string_view sv) const noexcept {
            return std::hash<std::string_view>{}(sv);
        }
        [[nodiscard]] size_t operator()(const std::string& s) const noexcept {
            return std::hash<std::string_view>{}(s);
        }
        [[nodiscard]] size_t operator()(const char* s) const noexcept {
            return std::hash<std::string_view>{}(s);
        }
    };

    struct Entry {
        CommandDescriptor descriptor;
        CommandFactory factory;
    };

    [[nodiscard]] static CommandResult validateAgainstDescriptor(const CommandDescriptor& desc,
                                                                 const CommandArgs& args);
    [[nodiscard]] static CommandArgs applyDefaults(const CommandDescriptor& desc,
                                                   const CommandArgs& args);

    std::unordered_map<std::string, Entry, TransparentStringHash, std::equal_to<>> m_entries;
};

} // namespace usd_vk
