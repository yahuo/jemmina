#pragma once

#include <QList>
#include <QObject>
#include <QVariantMap>
#include <functional>

#include "connections.h"
#include "macapps.h"
#include "secrets.h"
#include "session.h"
#include "sessioncontroller.h"

// The app's state: the saved connections, and the open remote desktop sessions.
class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(ConnectionStore *connections READ connections CONSTANT)
    Q_PROPERTY(QList<QObject *> sessions READ sessions NOTIFY sessionsChanged)
    // The applications of a Mac, to put one in the app launcher.
    Q_PROPERTY(MacApps *apps READ apps CONSTANT)
    // Something that went wrong outside a session, such as the keyring.
    Q_PROPERTY(QString notice READ notice NOTIFY noticeChanged)

public:
    using SessionFactory = SessionController::SessionFactory;

    // Tests pass a temp directory, a store of their own, fake sessions, and a
    // directory for the launchers.
    explicit Backend(const QString &configDirectory = {}, SecretStore *secrets = nullptr, SessionFactory factory = {},
                     const QString &launcherDirectory = {}, QObject *parent = nullptr);
    ~Backend() override;

    // What the command line asks for in place of the list: `--connect <id>`,
    // a connection to open right away, and with it `--app <bundle id>`, an
    // application of that Mac to bring up. `problem` says what is wrong with
    // the command line, when something is.
    struct Launch {
        QString connection;
        QString app;
        QString problem;

        // One Jemmina runs at a time, so a second start hands what it was
        // asked for to the first, over its socket, as this message, which the
        // first reads back. An empty one asks for the list.
        QByteArray message() const;
        static Launch fromMessage(const QByteArray &message);
    };
    static Launch launchFor(const QStringList &arguments);

    ConnectionStore *connections() { return &m_connections; }
    MacApps *apps() { return &m_apps; }
    QList<QObject *> sessions() const;
    QList<SessionController *> controllers() const { return m_sessions; }
    QString notice() const { return m_notice; }

    // Saves the fields of the editor; a "password" among them goes to the
    // keyring. Returns the connection's id, or nothing when the address is
    // not one its protocol can take.
    Q_INVOKABLE QString saveConnection(const QVariantMap &fields);
    Q_INVOKABLE void removeConnection(const QString &id);
    Q_INVOKABLE bool validAddress(const QString &protocol, const QString &address) const;

    // Opens the connection, or shows the window it is open in. An application
    // of a Mac is brought up once its desktop is, and the window made for it
    // goes by that application's launcher (see MacApps::desktopFileName).
    Q_INVOKABLE SessionController *open(const QString &id, const QString &app = {});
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
    MacApps m_apps;
    SecretStore *m_secrets;
    SessionFactory m_factory;
    QList<SessionController *> m_sessions;
    QString m_notice;
};
