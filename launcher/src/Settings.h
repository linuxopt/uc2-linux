#pragma once
#include <QObject>
#include <QString>

// Persistent launcher settings: $XDG_CONFIG_HOME/uc2-native/settings.toml
//   [game]
//   iso_path = "..."
class Settings : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString isoPath READ isoPath WRITE setIsoPath NOTIFY isoPathChanged)
public:
    explicit Settings(QObject *parent = nullptr);

    QString isoPath() const { return m_isoPath; }
    void setIsoPath(const QString &path);

    static QString configPath();

signals:
    void isoPathChanged();

private:
    void load();
    void save() const;

    QString m_isoPath;
};
