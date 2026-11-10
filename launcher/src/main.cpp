#include <QFont>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>

#include "GameIdentifier.h"
#include "Settings.h"

int main(int argc, char *argv[]) {
    QGuiApplication app(argc, argv);
    app.setApplicationName("uc2-native");
    app.setOrganizationName("uc2-native");
    QFont font("Inter");
    font.setFamilies({"Inter", "Noto Sans", "DejaVu Sans", "sans-serif"});
    app.setFont(font);
    QQuickStyle::setStyle("Basic");  // fully custom-styled controls

    Settings settings;
    GameIdentifier identifier;

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty("settings", &settings);
    engine.rootContext()->setContextProperty("identifier", &identifier);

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
