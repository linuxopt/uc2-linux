#include "Settings.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStandardPaths>
#include <QStringList>

#include <sstream>

#include <toml++/toml.hpp>

namespace {

// The table at a dotted section path; nullptr when missing (or not a table).
toml::table *find_section(toml::table &root, const QString &section, bool create) {
    toml::table *t = &root;
    for (const QString &part : section.split('.', Qt::SkipEmptyParts)) {
        const std::string k = part.toStdString();
        toml::node *n = t->get(k);
        if (!n || !n->is_table()) {
            if (!create) return nullptr;
            t->insert_or_assign(k, toml::table{});
            n = t->get(k);
        }
        t = n->as_table();
    }
    return t;
}

}  // namespace

struct Settings::Doc {
    toml::table root;
};

Settings::Settings(QObject *parent) : QObject(parent), m_doc(std::make_unique<Doc>()) { load(); }
Settings::~Settings() = default;

QString Settings::configPath() {
    QString base = qEnvironmentVariable("XDG_CONFIG_HOME");
    if (base.isEmpty()) base = QDir::homePath() + "/.config";
    return base + "/uc2-native/settings.toml";
}

void Settings::load() {
    m_doc->root = toml::table{};
    QFile f(configPath());
    if (!f.open(QIODevice::ReadOnly)) return;
    const QByteArray data = f.readAll();
    try {
        m_doc->root = toml::parse(std::string_view(data.constData(), size_t(data.size())));
    } catch (const toml::parse_error &) {
        // Malformed file: behave as if empty (it is rewritten on the next change).
    }
}

void Settings::save() const {
    const QString path = configPath();
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return;
    std::ostringstream os;
    os << m_doc->root << "\n";
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly)) return;
    out.write(QByteArray::fromStdString(os.str()));
    out.commit();
}

QString Settings::isoPath() const { return get("game", "iso_path").toString(); }

void Settings::setIsoPath(const QString &path) {
    if (path == isoPath()) return;
    set("game", "iso_path", path);
    emit isoPathChanged();
}

QVariant Settings::get(const QString &section, const QString &key, const QVariant &fallback) const {
    toml::table *t = find_section(m_doc->root, section, false);
    if (!t) return fallback;
    const toml::node *n = t->get(key.toStdString());
    if (!n) return fallback;
    if (auto v = n->value<bool>(); v && n->is_boolean()) return *v;
    if (n->is_integer()) return QVariant::fromValue(qlonglong(*n->value<int64_t>()));
    if (n->is_floating_point()) return *n->value<double>();
    if (n->is_string()) {
        const std::optional<std::string> s = n->value<std::string>();  // a copy, not a temporary
        return QString::fromUtf8(s->data(), qsizetype(s->size()));
    }
    if (const toml::array *arr = n->as_array()) {
        QStringList list;
        for (const auto &e : *arr)
            if (auto s = e.value<std::string>()) list << QString::fromUtf8(s->data(), qsizetype(s->size()));
        return list;
    }
    return fallback;
}

void Settings::set(const QString &section, const QString &key, const QVariant &value) {
    toml::table *t = find_section(m_doc->root, section, true);
    const std::string k = key.toStdString();
    switch (value.typeId()) {
        case QMetaType::Bool: t->insert_or_assign(k, value.toBool()); break;
        case QMetaType::Int:
        case QMetaType::UInt:
        case QMetaType::LongLong:
        case QMetaType::ULongLong: t->insert_or_assign(k, int64_t(value.toLongLong())); break;
        case QMetaType::Double:
        case QMetaType::Float: {
            // QML numbers arrive as doubles: keep whole numbers as integers.
            const double d = value.toDouble();
            if (d == double(int64_t(d)) && qAbs(d) < 1e15) t->insert_or_assign(k, int64_t(d));
            else t->insert_or_assign(k, d);
            break;
        }
        case QMetaType::QStringList: {
            toml::array arr;
            for (const QString &s : value.toStringList()) arr.push_back(s.toStdString());
            t->insert_or_assign(k, std::move(arr));
            break;
        }
        default:
            if (value.canConvert<QStringList>() && value.typeId() == QMetaType::QVariantList) {
                toml::array arr;
                for (const QString &s : value.toStringList()) arr.push_back(s.toStdString());
                t->insert_or_assign(k, std::move(arr));
            } else {
                t->insert_or_assign(k, value.toString().toStdString());
            }
    }
    save();
    emit changed(section, key);
}

void Settings::clearSection(const QString &section) {
    if (toml::table *t = find_section(m_doc->root, section, false)) {
        t->clear();
        save();
        emit changed(section, QString());
    }
}
