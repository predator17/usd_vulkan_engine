#pragma once

#include "command/command_types.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace usd_vk {

/**
 * @brief Pure-C++23 executable (and optionally undoable/coalescable) command interface.
 */
class ICommand {
public:
    virtual ~ICommand() = default;

    [[nodiscard]] virtual std::string_view id() const noexcept = 0;
    [[nodiscard]] virtual std::string label() const { return std::string(id()); }
    [[nodiscard]] virtual RiskTier riskTier() const noexcept { return RiskTier::SessionMutate; }
    [[nodiscard]] virtual bool isUndoable() const noexcept { return true; }

    [[nodiscard]] virtual CommandResult execute() = 0;
    [[nodiscard]] virtual CommandResult undo() {
        return CommandResult::failure("Command is not undoable");
    }
    [[nodiscard]] virtual CommandResult redo() {
        return execute();
    }

    /// Return true if an already-executed `next` command can be coalesced into `*this`.
    [[nodiscard]] virtual bool canMergeWith(const ICommand& /*next*/) const noexcept {
        return false;
    }

    /// Fold an already-executed `next` command into `*this` (keeping `*this` before-state and taking `next` after-state).
    virtual void mergeWith(ICommand& /*next*/) {}
};

/**
 * @brief Atomic composite command executing children sequentially with reverse rollback on failure.
 */
class CompoundCommand final : public ICommand {
public:
    explicit CompoundCommand(std::string displayLabel = "Compound",
                             std::string commandId = "compound")
        : m_id(std::move(commandId))
        , m_label(std::move(displayLabel)) {}

    CompoundCommand(std::string displayLabel,
                    std::vector<std::unique_ptr<ICommand>> children,
                    std::string commandId = "compound")
        : m_id(std::move(commandId))
        , m_label(std::move(displayLabel)) {
        m_children.reserve(children.size());
        for (auto& child : children) {
            if (child) {
                m_children.push_back(std::move(child));
            }
        }
    }

    void add(std::unique_ptr<ICommand> child) {
        if (child) {
            m_children.push_back(std::move(child));
        }
    }

    [[nodiscard]] bool empty() const noexcept { return m_children.empty(); }
    [[nodiscard]] size_t size() const noexcept { return m_children.size(); }

    [[nodiscard]] std::string_view id() const noexcept override { return m_id; }
    [[nodiscard]] std::string label() const override { return m_label; }

    [[nodiscard]] RiskTier riskTier() const noexcept override {
        RiskTier highest = RiskTier::ReadOnly;
        for (const auto& child : m_children) {
            if (static_cast<uint8_t>(child->riskTier()) > static_cast<uint8_t>(highest)) {
                highest = child->riskTier();
            }
        }
        return highest;
    }

    [[nodiscard]] bool isUndoable() const noexcept override {
        if (m_children.empty()) {
            return false;
        }
        for (const auto& child : m_children) {
            if (!child->isUndoable()) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] CommandResult execute() override {
        return runForward(false);
    }

    [[nodiscard]] CommandResult undo() override {
        if (!isUndoable()) {
            return CommandResult::failure("Compound command contains non-undoable children");
        }
        if (m_changedIndices.empty()) {
            return CommandResult::noOp("Compound command has no state changes to undo");
        }

        for (size_t k = m_changedIndices.size(); k > 0; --k) {
            const size_t idx = m_changedIndices[k - 1];
            const CommandResult res = m_children[idx]->undo();
            if (!res.ok) {
                return CommandResult::failure(
                    "Compound undo failed at child " + std::to_string(idx) + ": " + res.message);
            }
        }
        return CommandResult::success({}, true);
    }

    [[nodiscard]] CommandResult redo() override {
        return runForward(true);
    }

private:
    [[nodiscard]] CommandResult runForward(bool isRedoPass) {
        if (m_children.empty()) {
            return CommandResult::noOp("Empty compound command");
        }

        std::vector<size_t> changed;
        changed.reserve(m_children.size());

        for (size_t i = 0; i < m_children.size(); ++i) {
            const CommandResult res = isRedoPass ? m_children[i]->redo() : m_children[i]->execute();
            if (!res.ok) {
                bool rollbackError = false;
                for (size_t k = changed.size(); k > 0; --k) {
                    const size_t prevIdx = changed[k - 1];
                    if (m_children[prevIdx]->isUndoable()) {
                        const CommandResult undoRes = m_children[prevIdx]->undo();
                        if (!undoRes.ok) {
                            rollbackError = true;
                        }
                    }
                }
                std::string errMsg = "Compound command '" + m_label + "' failed at step " +
                                     std::to_string(i) + ": " + res.message;
                if (rollbackError) {
                    errMsg += " (rollback encountered errors)";
                }
                return CommandResult::failure(std::move(errMsg));
            }
            if (res.changed) {
                changed.push_back(i);
            }
        }

        m_changedIndices = std::move(changed);
        if (m_changedIndices.empty()) {
            return CommandResult::noOp();
        }
        return CommandResult::success({}, true);
    }

    std::string m_id;
    std::string m_label;
    std::vector<std::unique_ptr<ICommand>> m_children;
    std::vector<size_t> m_changedIndices;
};

/**
 * @brief Lightweight lambda-backed command convenience wrapper.
 */
class CallbackCommand final : public ICommand {
public:
    using ActionFn = std::function<CommandResult()>;

    CallbackCommand(std::string commandId,
                    std::string displayLabel,
                    RiskTier tier,
                    ActionFn executeFn,
                    ActionFn undoFn = {},
                    ActionFn redoFn = {})
        : m_id(std::move(commandId))
        , m_label(std::move(displayLabel))
        , m_riskTier(tier)
        , m_executeFn(std::move(executeFn))
        , m_undoFn(std::move(undoFn))
        , m_redoFn(std::move(redoFn)) {}

    [[nodiscard]] std::string_view id() const noexcept override { return m_id; }
    [[nodiscard]] std::string label() const override { return m_label; }
    [[nodiscard]] RiskTier riskTier() const noexcept override { return m_riskTier; }
    [[nodiscard]] bool isUndoable() const noexcept override { return static_cast<bool>(m_undoFn); }

    [[nodiscard]] CommandResult execute() override {
        if (!m_executeFn) {
            return CommandResult::failure("Command has no execute callback");
        }
        return m_executeFn();
    }

    [[nodiscard]] CommandResult undo() override {
        if (!m_undoFn) {
            return CommandResult::failure("Command is not undoable");
        }
        return m_undoFn();
    }

    [[nodiscard]] CommandResult redo() override {
        if (m_redoFn) {
            return m_redoFn();
        }
        return execute();
    }

private:
    std::string m_id;
    std::string m_label;
    RiskTier m_riskTier = RiskTier::SessionMutate;
    ActionFn m_executeFn;
    ActionFn m_undoFn;
    ActionFn m_redoFn;
};

} // namespace usd_vk
