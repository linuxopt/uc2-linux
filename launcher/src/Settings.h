#pragma once
#include <QObject>
#include <QString>
#include <QVariant>

#include <memory>

// Persistent settings shared by the launcher and the runtime:
// $XDG_CONFIG_HOME/uc2-native/settings.toml
//
//   [game]       iso_path
//   [graphics]   gpu, internal_scale, aspect, upscaler, sharpening, aa, ...
//   [display]    mode, vsync, fps_limit, mangohud
//   [fov]        horizontal, weapon, melee_distance
//   [controls]   device, sensitivity_x, ... ; [controls.keyboard] input = "Key"
//   [cheats]     toggles and sliders (local play only); codes
//
// get/set address a key inside a dotted section ("controls.keyboard").
// Values are bool, integer, float, string or string list. Every set writes
// the file atomically; unknown keys in the file are preserved.
class Settings : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString isoPath READ isoPath WRITE setIsoPath NOTIFY isoPathChanged)
public:
    explicit Settings(QObject *parent = nullptr);
    ~Settings() override;

    QString isoPath() const;
    void setIsoPath(const QString &path);

    Q_INVOKABLE QVariant get(const QString &section, const QString &key, const QVariant &fallback = {}) const;
    Q_INVOKABLE void set(const QString &section, const QString &key, const QVariant &value);
    // Removes every key of a section (e.g. "controls.keyboard" to restore defaults).
    Q_INVOKABLE void clearSection(const QString &section);

    static QString configPath();

signals:
    void isoPathChanged();
    void changed(const QString &section, const QString &key);

private:
    void load();
    void save() const;

    struct Doc;  // the parsed TOML document
    std::unique_ptr<Doc> m_doc;
};
