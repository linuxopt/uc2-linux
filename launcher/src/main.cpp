#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QFont>
#include <QIcon>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QtQml/qqml.h>
#include <QQuickStyle>

#include "GameBuilder.h"
#include "GameIdentifier.h"
#include "GameRunner.h"
#include "GpuInfo.h"
#include "LobbyClient.h"
#include "SaveManager.h"
#include "ShaderPrecompiler.h"
#include "Settings.h"

int main(int argc, char *argv[]) {
    QGuiApplication app(argc, argv);
    app.setApplicationName("uc2-native");
    app.setOrganizationName("uc2-native");
    // The desktop entry scripts/install-art.sh writes (uc2-native.desktop):
    // Wayland compositors match the window to it, and with it its icon.
    app.setDesktopFileName("uc2-native");
    QFont font("Inter");
    font.setFamilies({"Inter", "Noto Sans", "DejaVu Sans", "sans-serif"});
    app.setFont(font);
    QQuickStyle::setStyle("Basic");  // fully custom-styled controls

    // User-supplied art (never shipped in the AppImage): the game logo at
    // $XDG_DATA_HOME/uc2-native/art/icon.png is the Play tab's logo, and the
    // window icon is the icon theme's square "uc2-native" set that
    // scripts/install-art.sh makes from it (else the logo itself).
    const QString artDir =
        QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/uc2-native/art";
    const QString logoPath = artDir + "/icon.png";
    QString logoUrl;
    if (QFileInfo::exists(logoPath)) {
        app.setWindowIcon(QIcon::fromTheme("uc2-native", QIcon(logoPath)));
        logoUrl = QUrl::fromLocalFile(logoPath).toString();
    }

    Settings settings;
    GameIdentifier identifier;
    GameRunner game;
    GameBuilder builder;
    ShaderPrecompiler shaders;
    GpuInfo gpuInfo;
    SaveManager saveManager;
    LobbyClient lobby;
    qmlRegisterUncreatableType<LobbyClient>("UC2Launcher", 1, 0, "LobbyClient", "use the lobby context property");

    // Headless build, for checking the packaged app (packaging/test-appimage-
    // toolchain.sh): UC2_LAUNCHER_BUILD_ISO=<disc image> builds the game as
    // the Play tab's button does, prints the result and exits (0 on success).
    const QString buildIso = qEnvironmentVariable("UC2_LAUNCHER_BUILD_ISO");
    if (!buildIso.isEmpty()) {
        QObject::connect(&builder, &GameBuilder::finished, &app, [&](bool ok) {
            if (ok) {
                qInfo().noquote() << "built" << GamePaths::resolve().gameLib;
            } else {
                qCritical().noquote() << builder.error() << "\n" << builder.errorDetails();
            }
            QCoreApplication::exit(ok ? 0 : 1);
        });
        QTimer::singleShot(0, &app, [&] {
            if (!builder.build(buildIso)) {
                qCritical().noquote() << builder.error();
                QCoreApplication::exit(1);
            }
        });
        return app.exec();
    }

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty("settings", &settings);
    engine.rootContext()->setContextProperty("identifier", &identifier);
    engine.rootContext()->setContextProperty("game", &game);
    engine.rootContext()->setContextProperty("builder", &builder);
    engine.rootContext()->setContextProperty("shaders", &shaders);
    engine.rootContext()->setContextProperty("artLogo", logoUrl);
    engine.rootContext()->setContextProperty("gpuInfo", &gpuInfo);
    engine.rootContext()->setContextProperty("saveManager", &saveManager);
    engine.rootContext()->setContextProperty("lobby", &lobby);
    engine.rootContext()->setContextProperty("runtimeAbi", UC2_RUNTIME_ABI);

    const bool smoke = qEnvironmentVariableIntValue("UC2_LAUNCHER_SMOKE") != 0;
    QObject::connect(
        &engine, &QQmlApplicationEngine::objectCreated, &app,
        [&](QObject *obj, const QUrl &) {
            if (!obj) QCoreApplication::exit(1);
            else if (smoke) QMetaObject::invokeMethod(&app, &QCoreApplication::quit, Qt::QueuedConnection);
        },
        Qt::QueuedConnection);
    QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed, &app,
                     [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);

    engine.loadFromModule("UC2Launcher", "Main");
    return app.exec();
}
