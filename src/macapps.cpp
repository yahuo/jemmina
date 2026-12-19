#include "macapps.h"

#include <QDir>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <algorithm>

namespace {

// Asked of the Mac's /bin/sh, with nothing but what macOS brings. Without an
// argument it lists the applications in the Mac's application folders, each
// by the bundle id and the name in its Info.plist; with a bundle id it prints
// that application's icon as a PNG, which sips makes of its .icns in /tmp.
const char script[] = R"sh(key() { /usr/libexec/PlistBuddy -c "Print :$1" "$plist" 2>/dev/null; }
for app in /Applications/*.app /Applications/*/*.app /System/Applications/*.app /System/Applications/*/*.app \
    "$HOME"/Applications/*.app "$HOME"/Applications/*/*.app /System/Library/CoreServices/Finder.app; do
    plist="$app/Contents/Info.plist"
    [ -f "$plist" ] || continue
    id=$(key CFBundleIdentifier) || continue
    if [ -z "$1" ]; then
        name=$(key CFBundleDisplayName)
        [ -n "$name" ] || name=$(key CFBundleName)
        [ -n "$name" ] || { name=${app##*/}; name=${name%.app}; }
        printf '%s\t%s\n' "$id" "$name"
    elif [ "$id" = "$1" ]; then
        icon=$(key CFBundleIconFile) || exit 0
        dir=$(mktemp -d /tmp/jemmina.XXXXXX) || exit 0
        sips -s format png -Z 256 "$app/Contents/Resources/${icon%.icns}.icns" --out "$dir/icon.png" >/dev/null 2>&1 \
            && cat "$dir/icon.png"
        rm -f "$dir/icon.png"
        rmdir "$dir"
        exit 0
    fi
done
)sh";

// Asked of the Mac's /bin/sh with "open" and a bundle id: brings that
// application up and to the front, then says how its front window stands,
// "small" when it leaves room on the display and "filled" when it does not.
// The window list is read through JavaScript for Automation, which asks
// nobody's leave for it. A Mac that is locked brings the application up
// behind its lock and not to the front, so once the lock is gone, for as long
// as two minutes, it is brought to the front again and its window looked at:
// unless another application was asked for meanwhile, as the last one asked
// for is the one to end in front. Which that is, each says before anything
// else in a mark of its own, kept in the user's private temporary folder. macOS before 15 has no key that fills a window, and
// is not asked about one.
const char bringUp[] = R"sh(mark="$(getconf DARWIN_USER_TEMP_DIR)jemmina.front"
echo $$ > "$mark"
open -b "$2" || exit 1
[ "$(sw_vers -productVersion | cut -d. -f1)" -ge 15 ] 2>/dev/null || exit 0
n=0
while ioreg -n Root -d1 -a | grep -A1 CGSSessionScreenIsLocked | grep -q true; do
    n=$((n + 1))
    [ "$n" -lt 240 ] || exit 0
    sleep 0.5
done
[ "$(cat "$mark" 2>/dev/null)" = $$ ] || exit 0
[ "$n" -eq 0 ] || open -b "$2"
osascript -l JavaScript - "$2" 2>/dev/null <<'JS'
ObjC.import('CoreGraphics'); ObjC.import('AppKit');
function run(argv) {
    for (var i = 0; i < 20; i++) {
        var apps = $.NSRunningApplication.runningApplicationsWithBundleIdentifier(argv[0]);
        var app = apps.count > 0 ? apps.objectAtIndex(0) : null;
        if (app && app.active) {
            var room = $.NSScreen.mainScreen.visibleFrame.size;
            var windows = ObjC.deepUnwrap(ObjC.castRefToObject($.CGWindowListCopyWindowInfo($.kCGWindowListOptionOnScreenOnly, 0)));
            for (var j = 0; j < windows.length; j++) {
                var w = windows[j];
                if (w.kCGWindowOwnerPID === app.processIdentifier && w.kCGWindowLayer === 0)
                    return w.kCGWindowBounds.Width < room.width - 1 || w.kCGWindowBounds.Height < room.height - 1 ? 'small' : 'filled';
            }
        }
        delay(0.25);
    }
    return 'none';
}
JS
)sh";

// Where ssh goes for a connection: the host as the connection names it, so
// that what ~/.ssh/config and known_hosts say of that name holds, without the
// port, which is Screen Sharing's, and as the user who signs in there.
QString destination(const ConnectionStore::Connection &connection) {
    QString host;
    int port = 0;
    ConnectionStore::parseAddress(connection.address, &host, &port);
    return connection.username.isEmpty() ? host : connection.username + '@' + host;
}

// Runs a command on the Mac of a connection without ever asking anything:
// ssh gives up rather than prompt for a password or a host key, and soon when
// the Mac does not answer. `done` gets what the command printed, or why it
// failed in the last line ssh said, which tells the most.
void ask(const ConnectionStore::Connection &connection, const QStringList &command, const QByteArray &input,
         QObject *context, std::function<void(const QByteArray &answer, const QString &problem)> done) {
    auto *ssh = new QProcess(context);
    QObject::connect(ssh, &QProcess::finished, context, [ssh, done](int code, QProcess::ExitStatus status) {
        ssh->deleteLater();
        if (status == QProcess::NormalExit && code == 0) {
            done(ssh->readAllStandardOutput(), {});
            return;
        }
        const QStringList said = QString::fromUtf8(ssh->readAllStandardError()).split('\n', Qt::SkipEmptyParts);
        done({}, said.isEmpty() ? QStringLiteral("ssh ended with status %1").arg(code) : said.last().trimmed());
    });
    // There is no ssh to run. Told a turn later, as every other answer is.
    QObject::connect(
        ssh, &QProcess::errorOccurred, context,
        [ssh, done](QProcess::ProcessError error) {
            if (error != QProcess::FailedToStart)
                return;
            ssh->deleteLater();
            done({}, ssh->errorString());
        },
        Qt::QueuedConnection);
    ssh->start("ssh", QStringList{"-T", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", "--", destination(connection)}
                          + command);
    ssh->write(input);
    ssh->closeWriteChannel();
}

// Written beside the file and renamed over it, so the app launcher never
// reads half of one.
bool save(const QString &path, const QByteArray &contents) {
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size() && file.commit();
}

} // namespace

MacApps::MacApps(ConnectionStore *connections, const QString &launcherDirectory, QObject *parent)
    : QAbstractListModel(parent), m_connections(connections),
      m_directory(launcherDirectory.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::ApplicationsLocation)
                                              : launcherDirectory) {}

int MacApps::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_visible.size();
}

QVariant MacApps::data(const QModelIndex &index, int role) const {
    if (index.row() < 0 || index.row() >= m_visible.size())
        return {};
    const App &app = m_all[m_visible[index.row()]];
    return role == NameRole ? app.name : role == BundleIdRole ? app.bundleId : QVariant();
}

QHash<int, QByteArray> MacApps::roleNames() const {
    return {{NameRole, "name"}, {BundleIdRole, "bundleId"}};
}

void MacApps::setFilter(const QString &filter) {
    if (filter == m_filter)
        return;
    m_filter = filter;
    emit filterChanged();
    refresh();
}

void MacApps::load(const QString &connectionId) {
    const auto *connection = m_connections->find(connectionId);
    if (!connection)
        return;
    m_connection = connectionId;
    m_all.clear();
    refresh();
    m_busy = true;
    m_error.clear();
    m_added.clear();
    emit stateChanged();

    const int asking = ++m_asking;
    ask(*connection, {"/bin/sh", "-s"}, script, this, [this, asking](const QByteArray &answer, const QString &problem) {
        if (asking != m_asking)
            return;
        m_busy = false;
        if (problem.isEmpty()) {
            m_all = parse(answer);
            refresh();
        } else {
            m_error = unanswered(problem);
        }
        emit stateChanged();
    });
}

void MacApps::add(int row) {
    const auto *connection = m_connections->find(m_connection);
    if (m_busy || !connection || row < 0 || row >= m_visible.size())
        return;
    const App app = m_all[m_visible[row]];
    m_busy = true;
    m_error.clear();
    m_added.clear();
    emit stateChanged();

    // The launcher is written even when the list has moved on by then; only
    // what the list says of it is dropped.
    const int asking = ++m_asking;
    ask(*connection, {"/bin/sh", "-s", "--", app.bundleId}, script, this,
        [this, asking, app, id = m_connection](const QByteArray &answer, const QString &problem) {
            const QString error = !problem.isEmpty() ? unanswered(problem)
                                  : writeLauncher(id, app, answer) ? QString()
                                                                   : tr("The launcher could not be written.");
            if (asking != m_asking)
                return;
            m_busy = false;
            m_error = error;
            m_added = error.isEmpty() ? app.name : QString();
            emit stateChanged();
        });
}

QString MacApps::iconPath(const QString &connectionId, const QString &bundleId) const {
    return m_directory + "/icons/" + desktopFileName(connectionId, bundleId) + ".png";
}

bool MacApps::validBundleId(const QString &bundleId) {
    static const QRegularExpression valid("\\A[A-Za-z0-9._-]+\\z");
    return valid.match(bundleId).hasMatch();
}

QString MacApps::desktopFileName(const QString &connectionId, const QString &bundleId) {
    return "jemmina-" + connectionId + '-' + bundleId;
}

QList<MacApps::App> MacApps::parse(const QByteArray &listing) {
    QList<App> apps;
    for (const QString &line : QString::fromUtf8(listing).split('\n', Qt::SkipEmptyParts)) {
        // Anything the Mac's shell says on its way in has no tab, a bundle id
        // that could not be handed back to that shell is left out, and an
        // application the Mac has twice is listed once.
        const QString bundleId = line.section('\t', 0, 0), name = line.section('\t', 1).trimmed();
        if (name.isEmpty() || !validBundleId(bundleId)
            || std::any_of(apps.cbegin(), apps.cend(), [&](const App &app) { return app.bundleId == bundleId; }))
            continue;
        apps.append({name, bundleId});
    }
    std::sort(apps.begin(), apps.end(), [](const App &a, const App &b) {
        const int order = a.name.compare(b.name, Qt::CaseInsensitive);
        return order != 0 ? order < 0 : a.bundleId < b.bundleId;
    });
    return apps;
}

QString MacApps::desktopEntry(const QString &connectionId, const App &app, const QString &icon) {
    return QStringLiteral("[Desktop Entry]\n"
                          "Type=Application\n"
                          "Name=%1\n"
                          "Exec=jemmina --connect %2 --app %3\n"
                          "Icon=%4\n"
                          "Terminal=false\n"
                          "Categories=Network;RemoteAccess;\n"
                          "StartupWMClass=%5\n")
        .arg(app.name, connectionId, app.bundleId, icon, desktopFileName(connectionId, app.bundleId));
}

void MacApps::open(const ConnectionStore::Connection &connection, const QString &bundleId, QObject *context,
                   std::function<void(const QString &problem, bool small)> done) {
    if (!validBundleId(bundleId)) {
        done(QStringLiteral("it is not a bundle id"), false);
        return;
    }
    ask(connection, {"/bin/sh", "-s", "--", "open", bundleId}, bringUp, context,
        [done](const QByteArray &answer, const QString &problem) {
            // ssh starts with who it turned away, and the log this is for
            // takes no names (see log.h).
            static const QRegularExpression who("^[^@ ]+@");
            done(QString(problem).remove(who), answer.trimmed().endsWith("small"));
        });
}

// Why ssh failed, in its own words, and what it takes for it not to.
QString MacApps::unanswered(const QString &problem) {
    return tr("The Mac could not be asked over ssh: %1").arg(problem) + '\n'
           + tr("ssh has to get in without a question: Remote Login on at the Mac, a key of yours that it takes, "
                "and its host key known here.");
}

void MacApps::refresh() {
    beginResetModel();
    m_visible.clear();
    const QString needle = m_filter.trimmed();
    for (int i = 0; i < m_all.size(); ++i)
        if (needle.isEmpty() || m_all[i].name.contains(needle, Qt::CaseInsensitive)
            || m_all[i].bundleId.contains(needle, Qt::CaseInsensitive))
            m_visible.append(i);
    endResetModel();
    emit countChanged();
}

bool MacApps::writeLauncher(const QString &connectionId, const App &app, const QByteArray &answer) {
    // Anything the Mac's shell says on its way in comes before the picture.
    // An application without an icon sips can read takes Jemmina's.
    const qsizetype png = answer.indexOf("\x89PNG");
    QString icon = QStringLiteral("jemmina");
    if (png >= 0) {
        icon = iconPath(connectionId, app.bundleId);
        if (!QDir().mkpath(m_directory + "/icons") || !save(icon, answer.mid(png)))
            return false;
    }
    return QDir().mkpath(m_directory)
           && save(m_directory + '/' + desktopFileName(connectionId, app.bundleId) + ".desktop",
                   desktopEntry(connectionId, app, icon).toUtf8());
}
