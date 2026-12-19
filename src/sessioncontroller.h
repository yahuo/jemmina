#pragma once

#include <QObject>
#include <QSize>
#include <QTimer>
#include <QVariantMap>
#include <functional>

#include "connections.h"
#include "secrets.h"
#include "session.h"

// The lifecycle of one open remote desktop window: password lookup, session
// state, server questions, viewport settling, retry, and teardown.
class SessionController : public QObject {
    Q_OBJECT
    Q_PROPERTY(Session *session READ session NOTIFY sessionChanged)
    Q_PROPERTY(QString sessionId READ sessionId NOTIFY sessionChanged)
    Q_PROPERTY(QString sessionTitle READ sessionTitle NOTIFY sessionChanged)
    Q_PROPERTY(QString sessionProtocol READ sessionProtocol NOTIFY sessionChanged)
    // What the server is asking, for this window to put to the user: empty, or
    // a kind ("credentials" or "certificate") with its details.
    Q_PROPERTY(QVariantMap question READ question NOTIFY questionChanged)

public:
    using SessionFactory = std::function<Session *(const QString &protocol)>;

    SessionController(const QString &id, ConnectionStore *connections, SecretStore *secrets, SessionFactory factory,
                      QObject *sessionParent, QObject *parent = nullptr);
    ~SessionController() override;

    Session *session() const { return m_session; }
    QString sessionId() const { return m_sessionId; }
    QString sessionTitle() const;
    QString sessionProtocol() const;
    QVariantMap question() const { return m_question; }

    void open();
    void requestActivate();
    // Has the Mac bring an application up: now when its desktop is up, and
    // else once it is.
    void openApp(const QString &bundleId);

    Q_INVOKABLE void retry();
    // `reason` says, in the log, what closed it.
    Q_INVOKABLE void closeSession(const QString &reason = QString());
    Q_INVOKABLE void answerCredentials(const QString &username, const QString &password, bool remember);
    Q_INVOKABLE void answerCertificate(bool accept);
    Q_INVOKABLE void cancelQuestion();
    // The room the remote desktop has in this window, in device pixels.
    Q_INVOKABLE void setViewport(int width, int height, qreal scale);

signals:
    void sessionChanged();
    void questionChanged();
    void noticeRequested(const QString &notice);
    void activateRequested();
    void closed();

private:
    void start(const QString &password);
    void sessionStateChanged();
    void bringAppUp();
    void sendViewport();
    void localClipboardChanged();
    void remoteClipboardChanged(const QString &text);
    void remoteClipboardImageChanged(const QByteArray &png);
    void snapshotConnection();
    void drop();
    void setQuestion(const QVariantMap &question);

    ConnectionStore *m_connections;
    SecretStore *m_secrets;
    SessionFactory m_factory;
    QObject *m_sessionParent;
    Session *m_session = nullptr;
    QString m_sessionId;
    QString m_title;
    QString m_protocol;
    quint64 m_loginRevision = 0;
    // Counts the opens, so a password that arrives for an earlier one is dropped.
    int m_opening = 0;
    // The saved password was turned down, so the next try asks for one.
    bool m_skipSavedPassword = false;
    QVariantMap m_question;
    // What the user typed for this session, to keep once it has connected.
    QString m_typedUsername;
    QString m_typedPassword;
    bool m_remember = false;
    // The application the Mac is yet to bring up, by its bundle id.
    QString m_app;
    QSize m_viewport;
    qreal m_scale = 1;
    QTimer m_viewportSettled;
    // The text both clipboards hold, or the digest of the image they do, so
    // neither is handed back what it sent.
    QString m_sharedText;
    QByteArray m_sharedImage;
};
