#include "connections.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QUrl>
#include <QUuid>
#include <algorithm>

namespace {

constexpr int thumbnailJpegQuality = 80;

bool validThumbnailId(const QString &id) {
    if (id.isEmpty())
        return false;
    for (const QChar c : id) {
        const ushort u = c.unicode();
        const bool ok = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '-'
                        || u == '_';
        if (!ok)
            return false;
    }
    return true;
}

} // namespace

ConnectionStore::ConnectionStore(const QString &path, QObject *parent) : QAbstractListModel(parent), m_path(path) {
    load();
    refresh();
}

int ConnectionStore::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_visible.size();
}

QVariant ConnectionStore::data(const QModelIndex &index, int role) const {
    if (index.row() < 0 || index.row() >= m_visible.size())
        return {};
    const Connection &connection = m_all[m_visible[index.row()]];
    switch (role) {
    case IdRole: return connection.id;
    case NameRole: return connection.name;
    case ProtocolRole: return connection.protocol;
    case LastUsedRole: return connection.lastUsed;
    case RunsLinuxRole: return connection.runsLinux;
    case ThumbnailRole: {
        const QString path = thumbnailPath(connection.id);
        return !path.isEmpty() && QFileInfo::exists(path) ? QUrl::fromLocalFile(path).toString() : QString();
    }
    case ThumbnailRevisionRole: return m_thumbnailRevisions.value(connection.id, 0);
    }
    return {};
}

QHash<int, QByteArray> ConnectionStore::roleNames() const {
    return {{IdRole, "connectionId"},
            {NameRole, "name"},
            {ProtocolRole, "protocol"},
            {LastUsedRole, "lastUsed"},
            {RunsLinuxRole, "runsLinux"},
            {ThumbnailRole, "thumbnail"},
            {ThumbnailRevisionRole, "thumbnailRevision"}};
}

void ConnectionStore::setFilter(const QString &filter) {
    if (filter == m_filter)
        return;
    m_filter = filter;
    emit filterChanged();
    refresh();
}

const ConnectionStore::Connection *ConnectionStore::find(const QString &id) const {
    for (const Connection &connection : m_all)
        if (connection.id == id)
            return &connection;
    return nullptr;
}

QVariantMap ConnectionStore::get(const QString &id) const {
    const Connection *connection = find(id);
    if (!connection)
        return {};
    return {{"id", connection->id},           {"name", connection->name},
            {"title", connection->title()},   {"protocol", connection->protocol},
            {"address", connection->address}, {"username", connection->username},
            {"domain", connection->domain}};
}

QString ConnectionStore::idAt(int row) const {
    return row >= 0 && row < m_visible.size() ? m_all[m_visible[row]].id : QString();
}

int ConnectionStore::rowOf(const QString &id) const {
    for (int row = 0; row < m_visible.size(); ++row)
        if (m_all[m_visible[row]].id == id)
            return row;
    return -1;
}

QString ConnectionStore::save(const QVariantMap &fields) {
    Connection connection;
    if (const Connection *existing = find(fields.value("id").toString()))
        connection = *existing;
    else
        connection.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    connection.name = fields.value("name").toString().trimmed();
    connection.protocol = fields.value("protocol").toString();
    connection.address = fields.value("address").toString().trimmed();
    connection.username = fields.value("username").toString().trimmed();
    connection.domain = fields.value("domain").toString().trimmed();

    auto existing = std::find_if(m_all.begin(), m_all.end(), [&](const Connection &c) { return c.id == connection.id; });
    if (existing != m_all.end()) {
        const bool targetChanged = existing->protocol != connection.protocol || existing->address != connection.address;
        if (targetChanged || existing->username != connection.username || existing->domain != connection.domain
            || !fields.value("password").toString().isEmpty())
            ++connection.loginRevision;
        // Another machine has yet to say what it runs.
        if (targetChanged)
            connection.runsLinux = false;
        *existing = connection;
        if (targetChanged)
            removeThumbnail(connection.id);
    } else {
        m_all.append(connection);
    }
    write();
    refresh();
    return connection.id;
}

void ConnectionStore::remove(const QString &id) {
    const qsizetype before = m_all.size();
    m_all.removeIf([&](const Connection &connection) { return connection.id == id; });
    if (m_all.size() == before)
        return;
    const QString path = thumbnailPath(id);
    if (!path.isEmpty())
        QFile::remove(path);
    m_thumbnailRevisions.remove(id);
    write();
    refresh();
}

void ConnectionStore::setUsername(const QString &id, const QString &username) {
    for (Connection &connection : m_all) {
        if (connection.id != id || connection.username == username)
            continue;
        connection.username = username;
        write();
        refresh();
        return;
    }
}

void ConnectionStore::setRunsLinux(const QString &id, bool runsLinux) {
    for (Connection &connection : m_all) {
        if (connection.id != id || connection.runsLinux == runsLinux)
            continue;
        connection.runsLinux = runsLinux;
        write();
        refresh();
        return;
    }
}

void ConnectionStore::touch(const QString &id) {
    for (Connection &connection : m_all) {
        if (connection.id != id)
            continue;
        connection.lastUsed = QDateTime::currentMSecsSinceEpoch();
        write();
        refresh();
        return;
    }
}

QString ConnectionStore::thumbnailPath(const QString &id) const {
    if (!validThumbnailId(id))
        return {};
    return QFileInfo(m_path).absolutePath() + QStringLiteral("/thumbnails/") + id + QStringLiteral(".jpg");
}

bool ConnectionStore::saveThumbnail(const QString &id, const QImage &image) {
    if (image.isNull() || !find(id))
        return false;
    const QString path = thumbnailPath(id);
    if (path.isEmpty())
        return false;

    const QImage scaled = (image.width() > maxThumbnailSide || image.height() > maxThumbnailSide)
                              ? image.scaled(maxThumbnailSide, maxThumbnailSide, Qt::KeepAspectRatio,
                                             Qt::SmoothTransformation)
                              : image;
    const QString thumbDir = QFileInfo(path).absolutePath();
    QDir().mkpath(thumbDir);
    QFile::setPermissions(thumbDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    if (!scaled.save(&file, "JPG", thumbnailJpegQuality) || !file.commit())
        return false;

    m_thumbnailRevisions[id] = m_thumbnailRevisions.value(id, 0) + 1;
    const int row = rowOf(id);
    if (row >= 0) {
        const QModelIndex idx = index(row);
        emit dataChanged(idx, idx, {ThumbnailRole, ThumbnailRevisionRole});
    }
    return true;
}

void ConnectionStore::removeThumbnail(const QString &id) {
    const QString path = thumbnailPath(id);
    const bool existed = !path.isEmpty() && QFileInfo::exists(path);
    if (existed)
        QFile::remove(path);
    if (!existed && !m_thumbnailRevisions.contains(id))
        return;
    m_thumbnailRevisions[id] = m_thumbnailRevisions.value(id, 0) + 1;
    const int row = rowOf(id);
    if (row >= 0) {
        const QModelIndex idx = index(row);
        emit dataChanged(idx, idx, {ThumbnailRole, ThumbnailRevisionRole});
    }
}

bool ConnectionStore::parseAddress(const QString &address, QString *host, int *port) {
    QString text = address.trimmed();
    *port = 0;
    QString portText;
    if (text.startsWith('[')) {
        // An IPv6 address in brackets, as it must be to carry a port.
        const qsizetype end = text.indexOf(']');
        if (end < 0)
            return false;
        *host = text.mid(1, end - 1);
        const QString rest = text.mid(end + 1);
        if (!rest.isEmpty() && !rest.startsWith(':'))
            return false;
        portText = rest.mid(1);
        if (!rest.isEmpty() && portText.isEmpty())
            return false;
    } else if (text.count(':') == 1) {
        *host = text.section(':', 0, 0);
        portText = text.section(':', 1);
        if (portText.isEmpty())
            return false;
    } else {
        // No colon, or a bare IPv6 address.
        *host = text;
    }
    if (!portText.isEmpty()) {
        bool number = false;
        *port = portText.toInt(&number);
        if (!number || *port < 1 || *port > 65535)
            return false;
    }
    // A name that starts with a dash would be read as an option by the
    // programs it is handed to.
    return !host->isEmpty() && !host->contains(' ') && !host->startsWith('-');
}

int ConnectionStore::defaultPort(const QString &protocol) {
    if (protocol == "omarchy")
        return 0;
    return protocol == "rdp" ? 3389 : 5900;
}

void ConnectionStore::load() {
    QFile file(m_path);
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonArray saved = QJsonDocument::fromJson(file.readAll()).object().value("connections").toArray();
    for (const QJsonValue &value : saved) {
        const QJsonObject object = value.toObject();
        Connection connection;
        connection.id = object.value("id").toString();
        connection.name = object.value("name").toString();
        connection.protocol = object.value("protocol").toString();
        connection.address = object.value("address").toString();
        connection.username = object.value("username").toString();
        connection.domain = object.value("domain").toString();
        connection.lastUsed = qint64(object.value("lastUsed").toDouble());
        connection.runsLinux = object.value("runsLinux").toBool();
        if (!connection.id.isEmpty())
            m_all.append(connection);
    }
}

void ConnectionStore::write() {
    QJsonArray saved;
    for (const Connection &connection : m_all) {
        saved.append(QJsonObject{{"id", connection.id},
                                 {"name", connection.name},
                                 {"protocol", connection.protocol},
                                 {"address", connection.address},
                                 {"username", connection.username},
                                 {"domain", connection.domain},
                                 {"lastUsed", double(connection.lastUsed)},
                                 {"runsLinux", connection.runsLinux}});
    }
    QString error;
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    // Written beside the file and renamed over it, so a failure leaves the
    // list as it was rather than cut short.
    QSaveFile file(m_path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly) || file.write(QJsonDocument(QJsonObject{{"connections", saved}}).toJson()) < 0
        || !file.commit())
        error = file.errorString();
    if (error != m_error) {
        m_error = error;
        emit errorChanged();
    }
}

void ConnectionStore::refresh() {
    beginResetModel();
    std::sort(m_all.begin(), m_all.end(), [](const Connection &a, const Connection &b) {
        if (a.name.isEmpty() != b.name.isEmpty())
            return b.name.isEmpty();
        const int order = a.name.compare(b.name, Qt::CaseInsensitive);
        return order != 0 ? order < 0 : a.id < b.id;
    });
    m_visible.clear();
    const QString needle = m_filter.trimmed();
    for (int i = 0; i < m_all.size(); ++i) {
        const Connection &connection = m_all[i];
        if (needle.isEmpty() || connection.title().contains(needle, Qt::CaseInsensitive)
            || connection.address.contains(needle, Qt::CaseInsensitive)
            || connection.username.contains(needle, Qt::CaseInsensitive)
            || connection.protocol.contains(needle, Qt::CaseInsensitive))
            m_visible.append(i);
    }
    endResetModel();
    emit countChanged();
}
