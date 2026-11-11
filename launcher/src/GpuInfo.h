#pragma once
#include <QObject>
#include <QVariantList>

// The Vulkan GPUs on this machine, for the Graphics tab. Loads the Vulkan
// loader at run time (libvulkan.so.1), so the launcher starts without it.
// Each entry: {name, type ("discrete", "integrated", "virtual", "cpu",
// "other"), apiVersion ("1.4.309"), maxMsaa (1/2/4/8/16), vulkan11 (bool)}.
class GpuInfo : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList gpus READ gpus CONSTANT)
    Q_PROPERTY(QString error READ error CONSTANT)
public:
    explicit GpuInfo(QObject *parent = nullptr);
    QVariantList gpus() const { return m_gpus; }
    QString error() const { return m_error; }  // why no GPU is listed, or empty

private:
    QVariantList m_gpus;
    QString m_error;
};
