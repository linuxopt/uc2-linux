#include "SaveManager.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QVariantMap>

#include <algorithm>

SaveManager::SaveManager(QObject *parent) : QObject(parent) {}

QString SaveManager::dataDir() {
    QString base = qEnvironmentVariable("XDG_DATA_HOME");
    if (base.isEmpty()) base = QDir::homePath() + "/.local/share";
    return base + "/uc2-native";
}

QString SaveManager::savesRoot() const { return dataDir() + "/saves/E/UDATA/" + m_titleId; }

void SaveManager::setTitleId(const QString &id) {
    const QString lower = id.toLower();
    if (lower == m_titleId) return;
    m_titleId = lower;
    emit changed();
}

QString SaveManager::metaName(const QString &saveDir) {
    QFile f(saveDir + "/SaveMeta.xbx");
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QByteArray raw = f.read(4096);
    QString text;
    const bool bom16 = raw.size() >= 2 && uchar(raw[0]) == 0xFF && uchar(raw[1]) == 0xFE;
    if (bom16 || (raw.size() >= 2 && raw[1] == '\0')) {
        text = QString::fromUtf16(reinterpret_cast<const char16_t *>(raw.constData()), raw.size() / 2);
    } else {
        text = QString::fromLatin1(raw);
    }
    if (text.startsWith(QChar(0xFEFF))) text.remove(0, 1);
    for (const QString &line : text.split(QRegularExpression("[\r\n]"), Qt::SkipEmptyParts))
        if (line.startsWith("Name=", Qt::CaseInsensitive)) return line.mid(5).trimmed();
    return {};
}

QVariantList SaveManager::saves() const {
    struct S {
        QVariantMap m;
        QDateTime t;
    };
    std::vector<S> list;
    const QDir root(savesRoot());
    for (const QFileInfo &d : root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        qint64 bytes = 0;
        QDateTime newest = d.lastModified();
        QDirIterator it(d.absoluteFilePath(), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            bytes += it.fileInfo().size();
            newest = std::max(newest, it.fileInfo().lastModified());
        }
        QString name = metaName(d.absoluteFilePath());
        if (name.isEmpty()) name = d.fileName();
        QVariantMap m;
        m["id"] = d.fileName();
        m["name"] = name;
        m["path"] = d.absoluteFilePath();
        m["bytes"] = bytes;
        m["modified"] = newest.toString(Qt::ISODate);
        list.push_back({m, newest});
    }
    std::sort(list.begin(), list.end(), [](const S &a, const S &b) { return a.t > b.t; });
    QVariantList out;
    for (const S &s : list) out << s.m;
    return out;
}

bool SaveManager::remove(const QString &path) {
    const QString root = QDir(savesRoot()).canonicalPath();
    const QFileInfo fi(path);
    const QString target = fi.canonicalFilePath();
    // Only a direct child directory of the saves root may be deleted.
    if (root.isEmpty() || target.isEmpty() || !fi.isDir() || QFileInfo(target).absolutePath() != root) return false;
    const bool ok = QDir(target).removeRecursively();
    emit changed();
    return ok;
}

QString SaveManager::backupAll() const {
    const QDir src(savesRoot());
    if (!src.exists()) return {};
    const QString dst = dataDir() + "/save-backups/" + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss");
    QDirIterator it(src.absolutePath(), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    if (!QDir().mkpath(dst)) return {};
    while (it.hasNext()) {
        it.next();
        const QString rel = src.relativeFilePath(it.filePath());
        const QString to = dst + "/" + rel;
        if (!QDir().mkpath(QFileInfo(to).absolutePath()) || !QFile::copy(it.filePath(), to)) return {};
    }
    return dst;
}
