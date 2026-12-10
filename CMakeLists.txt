cmake_minimum_required(VERSION 3.20)
project(kio-protondrive VERSION 0.4.0 LANGUAGES CXX)

set(QT_MIN_VERSION 6.6)
set(KF_MIN_VERSION 6.0)

find_package(ECM ${KF_MIN_VERSION} REQUIRED NO_MODULE)
set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH})

include(KDEInstallDirs)
include(KDECMakeSettings)
include(KDECompilerSettings NO_POLICY_SCOPE)

find_package(Qt6 ${QT_MIN_VERSION} REQUIRED COMPONENTS Core Widgets)
find_package(KF6 ${KF_MIN_VERSION} REQUIRED COMPONENTS KIO CoreAddons Config)

add_definitions(-DQT_NO_CAST_FROM_ASCII -DQT_NO_CAST_TO_ASCII)

kcoreaddons_add_plugin(kio_protondrive SOURCES src/protondrive.cpp INSTALL_NAMESPACE "kf6/kio")
target_link_libraries(kio_protondrive Qt6::Core KF6::KIOCore KF6::ConfigCore)

add_executable(protondrive-access src/protondrive-access.cpp)
target_link_libraries(protondrive-access Qt6::Widgets)
install(TARGETS protondrive-access DESTINATION ${KDE_INSTALL_BINDIR})

install(PROGRAMS data/protondrive-helper data/proton-drive-guard DESTINATION ${KDE_INSTALL_BINDIR})
install(PROGRAMS data/protondrive-actions.desktop DESTINATION ${KDE_INSTALL_DATADIR}/kio/servicemenus)
install(FILES data/protondrive.desktop DESTINATION ${KDE_INSTALL_DATADIR}/remoteview)
