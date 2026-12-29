#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QImage>
#include <QList>
#include <QVariantMap>

// The saved connections, kept in one JSON file and shown as a list sorted by
// name. Passwords are never in it; they live in the keyring (see secrets.h).
class ConnectionStore : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(int total READ total NOTIFY countChanged)
    Q_PROPERTY(QString filter READ filter WRITE setFilter NOTIFY filterChanged)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)

public:
    enum Role {
        IdRole = Qt::UserRole + 1,
        NameRole,
        ProtocolRole,
        LastUsedRole,
        RunsLinuxRole,
        ThumbnailRole,
        ThumbnailRevisionRole,
    };

    static constexpr int maxThumbnailSide = 640;

    struct Connection {
        QString id;
        QString name;
        // "applehp", "rdp", "vnc" or "omarchy".
        QString protocol;
        // A host, optionally with a port: "mac.local", "10.0.0.5:3390", "[::1]:5901".
        QString address;
        QString username;
        QString domain;
        qint64 lastUsed = 0;
        // What the machine said of itself when it was last connected to.
        bool runsLinux = false;
        // In-memory only. An open window must not overwrite a newer login.
        quint64 loginRevision = 0;

        QString title() const { return name.isEmpty() ? address : name; }
    };

    explicit ConnectionStore(const QString &path, QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    // The rows the filter leaves, and every connection there is.
    int count() const { return m_visible.size(); }
    int total() const { return m_all.size(); }
    QString filter() const { return m_filter; }
    void setFilter(const QString &filter);
    // Why the last change could not be written, or empty.
    QString error() const { return m_error; }

    Q_INVOKABLE QVariantMap get(const QString &id) const;
    Q_INVOKABLE QString idAt(int row) const;
    Q_INVOKABLE int rowOf(const QString &id) const;

    const Connection *find(const QString &id) const;
    // Adds the connection, or replaces the one with its id. Returns the id.
    QString save(const QVariantMap &fields);
    void remove(const QString &id);
    void setUsername(const QString &id, const QString &username);
    void setRunsLinux(const QString &id, bool runsLinux);
    void touch(const QString &id);
    bool saveThumbnail(const QString &id, const QImage &image);
    void removeThumbnail(const QString &id);
    QString thumbnailPath(const QString &id) const;

    // The host and the port of an address; the port is 0 when it names none.
    static bool parseAddress(const QString &address, QString *host, int *port);
    static int defaultPort(const QString &protocol);

signals:
    void countChanged();
    void filterChanged();
    void errorChanged();

private:
    void load();
    void write();
    void refresh();

    QString m_path;
    QList<Connection> m_all;
    QList<int> m_visible;
    QHash<QString, int> m_thumbnailRevisions;
    QString m_filter;
    QString m_error;
};
