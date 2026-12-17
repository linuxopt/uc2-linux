#include <QDir>
#include <QFileInfo>
#include <QFont>
#include <QIcon>
#include <QStandardPaths>
#include <QUrl>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QtQml/qqml.h>
#include <QQuickStyle>

#include "AutoRebuild.h"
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
    AutoRebuild autoRebuild(&game, &builder);
    ShaderPrecompiler shaders;
    GpuInfo gpuInfo;
    SaveManager saveManager;
    LobbyClient lobby;
    qmlRegisterUncreatableType<LobbyClient>("UC2Launcher", 1, 0, "LobbyClient", "use the lobby context property");

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty("settings", &settings);
    engine.rootContext()->setContextProperty("identifier", &identifier);
    engine.rootContext()->setContextProperty("game", &game);
    engine.rootContext()->setContextProperty("builder", &builder);
    engine.rootContext()->setContextProperty("autoRebuild", &autoRebuild);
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
