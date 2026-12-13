#include "secrets.h"

#include <QEventLoopLocker>
#include <memory>

// GLib's headers have members named `signals`, which Qt defines as a keyword.
#undef signals
#include <libsecret/secret.h>

namespace {

const SecretSchema *schema() {
    static const SecretSchema schema = {"org.jemmina.Password",
                                        SECRET_SCHEMA_NONE,
                                        {{"connection", SECRET_SCHEMA_ATTRIBUTE_STRING}, {nullptr, SecretSchemaAttributeType(0)}},
                                        0,
                                        nullptr,
                                        nullptr,
                                        nullptr,
                                        nullptr,
                                        nullptr,
                                        nullptr,
                                        nullptr};
    return &schema;
}

QString take(GError *error) {
    if (!error)
        return {};
    const QString message = QString::fromUtf8(error->message);
    g_error_free(error);
    return message;
}

} // namespace

KeyringSecrets::KeyringSecrets(QObject *parent) : SecretStore(parent) {
    // One at a time, so a password stored and then looked up is found.
    m_pool.setMaxThreadCount(1);
}

KeyringSecrets::~KeyringSecrets() {
    m_pool.waitForDone();
}

void KeyringSecrets::lookup(const QString &id, std::function<void(const QString &password)> answer) {
    m_pool.start([this, id, answer] {
        GError *error = nullptr;
        gchar *found = secret_password_lookup_sync(schema(), nullptr, &error, "connection", id.toUtf8().constData(), nullptr);
        const QString password = QString::fromUtf8(found);
        if (found)
            secret_password_free(found);
        const QString problem = take(error);
        QMetaObject::invokeMethod(this, [this, answer, password, problem] {
            if (!problem.isEmpty())
                emit failed(problem);
            answer(password);
        }, Qt::QueuedConnection);
    });
}

void KeyringSecrets::store(const QString &id, const QString &title, const QString &password) {
    // Closing the window right after must not lose the password.
    auto keepRunning = std::make_shared<QEventLoopLocker>();
    m_pool.start([this, id, title, password, keepRunning] {
        GError *error = nullptr;
        secret_password_store_sync(schema(), SECRET_COLLECTION_DEFAULT, ("Jemmina: " + title).toUtf8().constData(),
                                   password.toUtf8().constData(), nullptr, &error, "connection", id.toUtf8().constData(),
                                   nullptr);
        const QString problem = take(error);
        QMetaObject::invokeMethod(this, [this, problem, keepRunning] {
            if (!problem.isEmpty())
                emit failed(problem);
        }, Qt::QueuedConnection);
    });
}

void KeyringSecrets::remove(const QString &id) {
    auto keepRunning = std::make_shared<QEventLoopLocker>();
    m_pool.start([this, id, keepRunning] {
        GError *error = nullptr;
        secret_password_clear_sync(schema(), nullptr, &error, "connection", id.toUtf8().constData(), nullptr);
        const QString problem = take(error);
        QMetaObject::invokeMethod(this, [this, problem, keepRunning] {
            if (!problem.isEmpty())
                emit failed(problem);
        }, Qt::QueuedConnection);
    });
}
