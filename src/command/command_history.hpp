#pragma once

#include "command/command.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>

namespace usd_vk {

/**
 * @brief Bounded undo/redo command history with optional command coalescing.
 *
 * Semantics:
 * - Failed or no-op (`!res.changed`) commands do not mutate undo or redo stacks.
 * - Non-undoable commands execute normally without disturbing the undo/redo stacks.
 * - Executing an undoable command that changes state clears the redo stack and either
 *   merges into the top undo entry (when `canMergeWith` returns true and no coalescing
 *   barrier is active) or pushes a new entry (trimming oldest entries past `maxDepth`).
 */
class CommandHistory {
public:
    static constexpr size_t kDefaultMaxDepth = 128;

    explicit CommandHistory(size_t maxDepth = kDefaultMaxDepth);

    [[nodiscard]] CommandResult execute(std::unique_ptr<ICommand> cmd);
    [[nodiscard]] CommandResult undo();
    [[nodiscard]] CommandResult redo();

    void clear();
    void breakCoalescing() noexcept { m_coalesceBarrier = true; }
    void setMaxDepth(size_t maxDepth);

    [[nodiscard]] size_t maxDepth() const noexcept { return m_maxDepth; }
    [[nodiscard]] bool canUndo() const noexcept { return !m_undoStack.empty(); }
    [[nodiscard]] bool canRedo() const noexcept { return !m_redoStack.empty(); }
    [[nodiscard]] size_t undoCount() const noexcept { return m_undoStack.size(); }
    [[nodiscard]] size_t redoCount() const noexcept { return m_redoStack.size(); }

    [[nodiscard]] std::string undoLabel() const;
    [[nodiscard]] std::string redoLabel() const;
    [[nodiscard]] const ICommand* peekUndo() const noexcept;
    [[nodiscard]] const ICommand* peekRedo() const noexcept;
    [[nodiscard]] uint64_t revision() const noexcept { return m_revision; }

private:
    void trimToMaxDepth();

    std::deque<std::unique_ptr<ICommand>> m_undoStack;
    std::deque<std::unique_ptr<ICommand>> m_redoStack;
    size_t m_maxDepth = kDefaultMaxDepth;
    uint64_t m_revision = 0;
    bool m_coalesceBarrier = false;
};

} // namespace usd_vk
