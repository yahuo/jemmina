#pragma once

#include <QObject>
#include <QThreadPool>
#include <functional>

// Where passwords are kept: the desktop's keyring, never the connections
// file. The tests use a store of their own.
class SecretStore : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    // Answers later, on the caller's thread, with the password saved for the
    // connection, or an empty one when there is none.
    virtual void lookup(const QString &id, std::function<void(const QString &password)> answer) = 0;
    virtual void store(const QString &id, const QString &title, const QString &password) = 0;
    virtual void remove(const QString &id) = 0;

signals:
    // The keyring could not be reached or turned the request down.
    void failed(const QString &message);
};

// The Secret Service (GNOME Keyring on Omarchy) through libsecret. Its calls
// can wait on the user unlocking the keyring, so they run off the GUI thread.
class KeyringSecrets : public SecretStore {
    Q_OBJECT

public:
    explicit KeyringSecrets(QObject *parent = nullptr);
    ~KeyringSecrets() override;

    void lookup(const QString &id, std::function<void(const QString &password)> answer) override;
    void store(const QString &id, const QString &title, const QString &password) override;
    void remove(const QString &id) override;

private:
    QThreadPool m_pool;
};
