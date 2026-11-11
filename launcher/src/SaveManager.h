#pragma once
#include <QObject>
#include <QString>
#include <QVariantList>

// The game's saves on the emulated hard disk (E:), for the Saves tab.
//
// Xbox titles keep user saves in E:\UDATA\<title id>\<save id>\, each with a
// SaveMeta.xbx (UTF-16 "Name=..." lines). E: is <data dir>/saves/E.
class SaveManager : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString titleId READ titleId WRITE setTitleId NOTIFY changed)
    Q_PROPERTY(QString savesRoot READ savesRoot CONSTANT)
public:
    explicit SaveManager(QObject *parent = nullptr);

    // <data dir>: $XDG_DATA_HOME/uc2-native (or ~/.local/share/uc2-native).
    static QString dataDir();
    QString savesRoot() const;  // <data dir>/saves/E/UDATA/<title id>
    QString titleId() const { return m_titleId; }
    void setTitleId(const QString &id);

    // [{id, name, path, bytes, modified (ISO date-time)}], newest first.
    Q_INVOKABLE QVariantList saves() const;
    // Deletes one save directory; refuses anything outside savesRoot().
    Q_INVOKABLE bool remove(const QString &path);
    // Copies every save to <data dir>/save-backups/<timestamp>; returns that
    // directory, or an empty string on failure.
    Q_INVOKABLE QString backupAll() const;

    // Reads the display name from a SaveMeta.xbx (empty when missing).
    static QString metaName(const QString &saveDir);

signals:
    void changed();

private:
    QString m_titleId = "4d570021";  // Unreal Championship 2
};
