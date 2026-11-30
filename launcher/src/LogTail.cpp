#include "LogTail.h"

#include <QFile>
#include <QStringList>

QString logTail(const QString &path, int lines, bool skipCommands) {
    QFile f(path);
    if (lines <= 0 || !f.open(QIODevice::ReadOnly)) return {};
    constexpr qint64 kMax = 256 * 1024;
    const qint64 size = f.size();
    if (size > kMax) f.seek(size - kMax);
    QStringList all = QString::fromUtf8(f.readAll()).split('\n');
    if (size > kMax && !all.isEmpty()) all.removeFirst();  // a partial line
    QStringList kept;
    for (int i = all.size() - 1; i >= 0 && kept.size() < lines; i--) {
        QString l = all.at(i);
        if (l.endsWith('\r')) l.chop(1);
        if (l.trimmed().isEmpty()) continue;
        if (skipCommands && l.startsWith("$ ")) continue;
        kept.prepend(l);
    }
    return kept.join('\n');
}
