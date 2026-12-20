#pragma once

#include <QList>
#include <QObject>
#include <QVariantMap>
#include <functional>

#include "connections.h"
#include "secrets.h"
#include "session.h"
#include "sessioncontroller.h"

// The app's state: the saved connections, and the open remote desktop sessions.
class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(ConnectionStore *connections READ connections CONSTANT)
    Q_PROPERTY(QList<QObject *> sessions READ sessions NOTIFY sessionsChanged)
    // Something that went wrong outside a session, such as the keyring.
    Q_PROPERTY(QString notice READ notice NOTIFY noticeChanged)

public:
    using SessionFactory = SessionController::SessionFactory;

    // Tests pass a temp directory, a store of their own, and fake sessions.
    explicit Backend(const QString &configDirectory = {}, SecretStore *secrets = nullptr, SessionFactory factory = {},
                     QObject *parent = nullptr);
    ~Backend() override;

    ConnectionStore *connections() { return &m_connections; }
    QList<QObject *> sessions() const;
    QList<SessionController *> controllers() const { return m_sessions; }
    QString notice() const { return m_notice; }

    // Saves the fields of the editor; a "password" among them goes to the
    // keyring. Returns the connection's id, or nothing when the address is
    // not one its protocol can take.
    Q_INVOKABLE QString saveConnection(const QVariantMap &fields);
    Q_INVOKABLE void removeConnection(const QString &id);
    Q_INVOKABLE bool validAddress(const QString &protocol, const QString &address) const;

    Q_INVOKABLE SessionController *open(const QString &id);
    Q_INVOKABLE SessionController *sessionFor(const QString &id) const;
    Q_INVOKABLE void dismissNotice();

signals:
    void sessionsChanged();
    void sessionOpened(SessionController *controller);
    void sessionActivated(SessionController *controller);
    void sessionClosed(SessionController *controller);
    void noticeChanged();

private:
    void setNotice(const QString &notice);

    ConnectionStore m_connections;
    SecretStore *m_secrets;
    SessionFactory m_factory;
    QList<SessionController *> m_sessions;
    QString m_notice;
};
