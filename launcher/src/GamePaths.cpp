#include "GamePaths.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

namespace {

QString envOr(const char *name, const QString &fallback) {
    const QString v = qEnvironmentVariable(name);
    return v.isEmpty() ? fallback : v;
}

}  // namespace

GamePaths GamePaths::resolve() {
    GamePaths p;
    const QString bin = QCoreApplication::applicationDirPath();
    p.runtime = envOr("UC2_RUN", bin + "/uc2-run");
    p.xrecomp = envOr("UC2_XRECOMP", bin + "/xrecomp");
    p.includeDir = envOr("UC2_INCLUDE", QDir::cleanPath(bin + "/../include"));
    p.runtimeLib = envOr("UC2_RUNTIME_LIB", QDir::cleanPath(bin + "/../lib/libuc2rt.so"));
    p.toolchainDir = envOr("UC2_TOOLCHAIN", QDir::cleanPath(bin + "/../lib/uc2-toolchain"));
    p.dataDir = envOr("UC2_DATA_DIR",
                      QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/uc2-native");
    p.gameDir = p.dataDir + "/game";
    p.gameLibOverridden = !qEnvironmentVariable("UC2_GAME_LIB").isEmpty();
    p.gameLib = envOr("UC2_GAME_LIB", p.gameDir + "/uc2_game.so");
    p.logPath = envOr("UC2_RUN_LOG", p.dataDir + "/logs/last-run.log");
    p.hints = p.dataDir + "/build/hints.txt";
    return p;
}
