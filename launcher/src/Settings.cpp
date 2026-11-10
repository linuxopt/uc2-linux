#include "Settings.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStandardPaths>

#include <toml++/toml.hpp>

Settings::Settings(QObject *parent) : QObject(parent) { load(); }

QString Settings::configPath() {
    QString base = qEnvironmentVariable("XDG_CONFIG_HOME");
    if (base.isEmpty()) base = QDir::homePath() + "/.config";
    return base + "/uc2-native/settings.toml";
}

void Settings::load() {
    m_isoPath.clear();
    QFile f(configPath());
    if (!f.open(QIODevice::ReadOnly)) return;
    const QByteArray data = f.readAll();
    try {
        const toml::table tbl = toml::parse(std::string_view(data.constData(), size_t(data.size())));
        if (auto v = tbl["game"]["iso_path"].value<std::string>())
            m_isoPath = QString::fromUtf8(v->data(), qsizetype(v->size()));
    } catch (const toml::parse_error &) {
        // Malformed file: behave as if empty.
    }
}

void Settings::save() const {
    const QString path = configPath();
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return;
    toml::table game;
    game.insert("iso_path", m_isoPath.toStdString());
    toml::table root;
    root.insert("game", std::move(game));
    std::ostringstream os;
    os << root << "\n";
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly)) return;
    out.write(QByteArray::fromStdString(os.str()));
    out.commit();
}

void Settings::setIsoPath(const QString &path) {
    if (path == m_isoPath) return;
    m_isoPath = path;
    save();
    emit isoPathChanged();
}
