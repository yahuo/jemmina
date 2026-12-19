#pragma once

#include <QAbstractListModel>
#include <QList>
#include <functional>

#include "connections.h"

// The applications of a Mac, for the app launcher here. A Mac's picture, keys
// and sound are its Screen Sharing session's; beside that the Mac is asked
// over ssh, with the user's own keys and never a question, which applications
// it has, for the icon of one, and to bring one up. This is the list the
// window picks from: one Mac's applications, narrowed by a filter, and the
// launcher written for the one picked.
class MacApps : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(QString filter READ filter WRITE setFilter NOTIFY filterChanged)
    // The Mac is being asked, for its applications or for an icon.
    Q_PROPERTY(bool busy READ busy NOTIFY stateChanged)
    // Why the Mac gave no answer, or the launcher was not written; or empty.
    Q_PROPERTY(QString error READ error NOTIFY stateChanged)
    // The name of the application whose launcher was written last, or empty.
    Q_PROPERTY(QString added READ added NOTIFY stateChanged)

public:
    enum Role { NameRole = Qt::UserRole + 1, BundleIdRole };

    struct App {
        QString name;
        QString bundleId;
    };

    // Tests pass a temp directory for the launchers, and put an ssh of their
    // own first on the PATH.
    explicit MacApps(ConnectionStore *connections, const QString &launcherDirectory = {}, QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const { return m_visible.size(); }
    QString filter() const { return m_filter; }
    void setFilter(const QString &filter);
    bool busy() const { return m_busy; }
    QString error() const { return m_error; }
    QString added() const { return m_added; }

    // Asks the Mac of this connection for its applications.
    Q_INVOKABLE void load(const QString &connectionId);
    // Writes the launcher of the application on this row, with its icon.
    Q_INVOKABLE void add(int row);
    // Where the icon of an application's launcher is kept.
    QString iconPath(const QString &connectionId, const QString &bundleId) const;

    // A bundle id is handed to the Mac's shell, so it is one only when made
    // of nothing but letters, digits, dots, hyphens and underscores (Image
    // Capture is com.apple.Image_Capture).
    static bool validBundleId(const QString &bundleId);
    // What the launcher of a Mac's application is called, and so its window
    // (the Wayland app_id): the compositor shows the two as one.
    static QString desktopFileName(const QString &connectionId, const QString &bundleId);
    // What the Mac lists, a line for each application ("<bundle id>\t<name>"),
    // as the applications it names, sorted by name.
    static QList<App> parse(const QByteArray &listing);
    // The launcher's file: `jemmina --connect <connection> --app <bundle id>`
    // under the application's own name and icon.
    static QString desktopEntry(const QString &connectionId, const App &app, const QString &icon);
    // Tells the Mac of a connection to bring an application up, and to the
    // front. `done` hears why that failed, or nothing when it worked, and
    // then whether the application's window leaves room on the Mac's display.
    static void open(const ConnectionStore::Connection &connection, const QString &bundleId, QObject *context,
                     std::function<void(const QString &problem, bool small)> done);

signals:
    void countChanged();
    void filterChanged();
    void stateChanged();

private:
    void refresh();
    static QString unanswered(const QString &problem);
    bool writeLauncher(const QString &connectionId, const App &app, const QByteArray &answer);

    ConnectionStore *m_connections;
    QString m_directory;
    // The connection whose Mac was asked last.
    QString m_connection;
    QList<App> m_all;
    QList<int> m_visible;
    QString m_filter;
    bool m_busy = false;
    QString m_error;
    QString m_added;
    // Counts the askings, so an answer to an earlier one is dropped.
    int m_asking = 0;
};
