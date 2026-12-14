#include "log.h"

Q_LOGGING_CATEGORY(lcSession, "jemmina.session", QtInfoMsg)

QString sessionLogTag(const QString &connectionId, const QString &protocol) {
    return QStringLiteral("[%1 %2]").arg(connectionId.left(8), protocol);
}
