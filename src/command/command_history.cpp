#include "command/command_history.hpp"

#include <utility>

namespace usd_vk {

CommandHistory::CommandHistory(size_t maxDepth)
    : m_maxDepth(maxDepth) {}

CommandResult CommandHistory::execute(std::unique_ptr<ICommand> cmd) {
    if (!cmd) {
        return CommandResult::failure("Cannot execute null command");
    }

    CommandResult res = cmd->execute();
    if (!res.ok || !res.changed || !cmd->isUndoable()) {
        return res;
    }

    m_redoStack.clear();

    if (!m_undoStack.empty() && !m_coalesceBarrier && m_undoStack.back()->canMergeWith(*cmd)) {
        m_undoStack.back()->mergeWith(*cmd);
    } else {
        m_undoStack.push_back(std::move(cmd));
        trimToMaxDepth();
    }

    m_coalesceBarrier = false;
    ++m_revision;
    return res;
}

CommandResult CommandHistory::undo() {
    if (m_undoStack.empty()) {
        return CommandResult::noOp("Nothing to undo");
    }

    CommandResult res = m_undoStack.back()->undo();
    if (!res.ok) {
        return res;
    }

    m_redoStack.push_back(std::move(m_undoStack.back()));
    m_undoStack.pop_back();
    m_coalesceBarrier = true;
    ++m_revision;
    return res;
}

CommandResult CommandHistory::redo() {
    if (m_redoStack.empty()) {
        return CommandResult::noOp("Nothing to redo");
    }

    CommandResult res = m_redoStack.back()->redo();
    if (!res.ok) {
        return res;
    }

    m_undoStack.push_back(std::move(m_redoStack.back()));
    m_redoStack.pop_back();
    trimToMaxDepth();
    m_coalesceBarrier = true;
    ++m_revision;
    return res;
}

void CommandHistory::clear() {
    if (m_undoStack.empty() && m_redoStack.empty()) {
        return;
    }
    m_undoStack.clear();
    m_redoStack.clear();
    m_coalesceBarrier = false;
    ++m_revision;
}

void CommandHistory::setMaxDepth(size_t maxDepth) {
    m_maxDepth = maxDepth;
    const size_t before = m_undoStack.size();
    trimToMaxDepth();
    if (m_undoStack.size() != before) {
        ++m_revision;
    }
}

std::string CommandHistory::undoLabel() const {
    return m_undoStack.empty() ? std::string{} : m_undoStack.back()->label();
}

std::string CommandHistory::redoLabel() const {
    return m_redoStack.empty() ? std::string{} : m_redoStack.back()->label();
}

const ICommand* CommandHistory::peekUndo() const noexcept {
    return m_undoStack.empty() ? nullptr : m_undoStack.back().get();
}

const ICommand* CommandHistory::peekRedo() const noexcept {
    return m_redoStack.empty() ? nullptr : m_redoStack.back().get();
}

void CommandHistory::trimToMaxDepth() {
    if (m_maxDepth == 0) {
        return;
    }
    while (m_undoStack.size() > m_maxDepth) {
        m_undoStack.pop_front();
    }
}

} // namespace usd_vk
