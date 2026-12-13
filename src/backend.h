#pragma once

#include <QObject>
#include <QSize>
#include <QTimer>
#include <QVariantMap>
#include <functional>

#include "connections.h"
#include "secrets.h"
#include "session.h"

// The app's state: the saved connections, and the one session the window
// shows, from the password lookup to the question a server asks on the way.
class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(ConnectionStore *connections READ connections CONSTANT)
    Q_PROPERTY(Session *session READ session NOTIFY sessionChanged)
    // The connection being opened or shown, from the moment it is picked.
    Q_PROPERTY(QString sessionId READ sessionId NOTIFY sessionChanged)
    Q_PROPERTY(QString sessionTitle READ sessionTitle NOTIFY sessionChanged)
    Q_PROPERTY(QString sessionProtocol READ sessionProtocol NOTIFY sessionChanged)
    // What the server is asking, for the window to put to the user: empty, or
    // a kind ("credentials" or "certificate") with its details.
    Q_PROPERTY(QVariantMap question READ question NOTIFY questionChanged)
    // Something that went wrong outside a session, such as the keyring.
    Q_PROPERTY(QString notice READ notice NOTIFY noticeChanged)

public:
    using SessionFactory = std::function<Session *(const QString &protocol)>;
    // Starts a program of its own, and says whether it started.
    using Launcher = std::function<bool(const QString &program, const QStringList &arguments)>;

    // Tests pass a temp directory, a store of their own, fake sessions, and
    // a launcher that starts nothing.
    explicit Backend(const QString &configDirectory = {}, SecretStore *secrets = nullptr, SessionFactory factory = {},
                     Launcher launcher = {}, QObject *parent = nullptr);
    ~Backend() override;

    ConnectionStore *connections() { return &m_connections; }
    Session *session() const { return m_session; }
    QString sessionId() const { return m_sessionId; }
    QString sessionTitle() const;
    QString sessionProtocol() const;
    QVariantMap question() const { return m_question; }
    QString notice() const { return m_notice; }

    // Saves the fields of the editor; a "password" among them goes to the
    // keyring. Returns the connection's id, or nothing when the address is
    // not one its protocol can take.
    Q_INVOKABLE QString saveConnection(const QVariantMap &fields);
    Q_INVOKABLE void removeConnection(const QString &id);
    Q_INVOKABLE bool validAddress(const QString &protocol, const QString &address) const;

    Q_INVOKABLE void open(const QString &id);
    Q_INVOKABLE void retry();
    Q_INVOKABLE void closeSession();
    Q_INVOKABLE void answerCredentials(const QString &username, const QString &password, bool remember);
    Q_INVOKABLE void answerCertificate(bool accept);
    Q_INVOKABLE void cancelQuestion();
    // The room the remote desktop has in the window, in device pixels.
    Q_INVOKABLE void setViewport(int width, int height, qreal scale);
    Q_INVOKABLE void dismissNotice();

signals:
    void sessionChanged();
    void questionChanged();
    void noticeChanged();

private:
    void start(const QString &password);
    void openRemoteOmarchy(const ConnectionStore::Connection &connection);
    void sessionStateChanged();
    void drop();
    void setQuestion(const QVariantMap &question);
    void setNotice(const QString &notice);

    ConnectionStore m_connections;
    SecretStore *m_secrets;
    SessionFactory m_factory;
    Launcher m_launcher;
    Session *m_session = nullptr;
    QString m_sessionId;
    // Counts the opens, so a password that arrives for an earlier one is dropped.
    int m_opening = 0;
    // The saved password was turned down, so the next try asks for one.
    bool m_skipSavedPassword = false;
    QVariantMap m_question;
    QString m_notice;
    // What the user typed for this session, to keep once it has connected.
    QString m_typedUsername;
    QString m_typedPassword;
    bool m_remember = false;
    QSize m_viewport;
    qreal m_scale = 1;
    QTimer m_viewportSettled;
};
