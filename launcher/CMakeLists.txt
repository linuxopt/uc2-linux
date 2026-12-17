cmake_minimum_required(VERSION 3.21)
project(uc2-launcher LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Network Quick QuickControls2 Test)
qt_standard_project_setup(REQUIRES 6.5)

include(FetchContent)
FetchContent_Declare(tomlplusplus
    GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git
    GIT_TAG v3.4.0)
FetchContent_MakeAvailable(tomlplusplus)

# Non-GUI logic shared by the app and the tests.
add_library(uc2core STATIC src/GameIdentifier.h src/GameIdentifier.cpp src/Settings.h src/Settings.cpp
    src/GpuInfo.h src/GpuInfo.cpp src/SaveManager.h src/SaveManager.cpp src/LobbyClient.h src/LobbyClient.cpp
    src/AutoRebuild.h src/AutoRebuild.cpp src/GameRunner.h src/GameRunner.cpp src/GamePaths.h src/GamePaths.cpp src/GameBuilder.h src/GameBuilder.cpp src/LogTail.h src/LogTail.cpp src/ShaderPrecompiler.h src/ShaderPrecompiler.cpp)
target_include_directories(uc2core PUBLIC src)
# The runtime's exit codes (uc2rt/exit_codes.h), shared with the launcher.
target_include_directories(uc2core PUBLIC ../runtime/include)
target_link_libraries(uc2core PUBLIC Qt6::Core Qt6::Network PRIVATE tomlplusplus::tomlplusplus ${CMAKE_DL_LIBS})
# The runtime ABI version, single-sourced from guest.h: the online build check
# uses it so players only meet others running the same runtime.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../runtime/include/uc2rt/guest.h" _abi REGEX "^#define UC2RT_ABI_VERSION ")
string(REGEX REPLACE ".*UC2RT_ABI_VERSION ([0-9]+).*" "\\1" UC2_RUNTIME_ABI "${_abi}")
target_compile_definitions(uc2core PUBLIC UC2_RUNTIME_ABI=${UC2_RUNTIME_ABI})

qt_add_executable(uc2-launcher src/main.cpp)
set_source_files_properties(qml/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
# NO_LINT: the generated qmllint target breaks on build paths containing commas.
qt_add_qml_module(uc2-launcher
    URI UC2Launcher
    NO_LINT
    VERSION 1.0
    QML_FILES qml/Main.qml qml/SetupPage.qml qml/MainPage.qml qml/Panel.qml qml/Placeholder.qml qml/Theme.qml
              qml/SectionTitle.qml qml/SettingCombo.qml qml/SettingSlider.qml qml/SettingSwitch.qml
              qml/KeyBinding.qml qml/GraphicsTab.qml qml/ControlsTab.qml qml/CheatsTab.qml qml/SavesTab.qml
              qml/OnlineTab.qml qml/AccentButton.qml qml/PlayTab.qml qml/DiscPicker.qml qml/GameplayTab.qml qml/ErrorBox.qml
    RESOURCES assets/background-default.svg
)
target_link_libraries(uc2-launcher PRIVATE uc2core Qt6::Quick Qt6::QuickControls2)

enable_testing()
foreach(t gameidentifier settings savemanager lobbyclient gamerunner gamebuilder autorebuild shaderprecompiler)
    qt_add_executable(tst_${t} tests/tst_${t}.cpp)
    target_link_libraries(tst_${t} PRIVATE uc2core Qt6::Test)
    add_test(NAME tst_${t} COMMAND tst_${t})
endforeach()
target_compile_definitions(tst_lobbyclient PRIVATE
    LOBBY_SERVER="${CMAKE_CURRENT_SOURCE_DIR}/../server/uc2_lobby_server.py")
target_compile_definitions(tst_gameidentifier PRIVATE
    FAKE_XRECOMP="${CMAKE_CURRENT_SOURCE_DIR}/tests/fake-xrecomp.sh")
