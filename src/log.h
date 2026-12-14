#pragma once

#include <QLoggingCategory>
#include <QString>

// How each session goes: its states, why it ended, why its window closed, and
// the sizes asked of the remote desktop. Written to stderr, so the journal has
// it: `journalctl --user -t jemmina`. Never a name or a password, and nothing
// for each frame or each input event.
Q_DECLARE_LOGGING_CATEGORY(lcSession)

// What every line about one session starts with: the connection's id, short,
// and its protocol.
QString sessionLogTag(const QString &connectionId, const QString &protocol);
