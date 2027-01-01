# BoardGen: headless 6-player AI-vs-AI games that write board snapshots for training
# the board VAE. Console app, no widgets, no OpenGL.

QT       += core gui
QT       -= widgets
CONFIG   += c++17 console
CONFIG   -= app_bundle
TARGET    = BoardGen

DEFINES  += HEADLESS_ENGINE QT_NO_DEBUG_OUTPUT

INCLUDEPATH += $$PWD $$PWD/AI $$PWD/headless

SOURCES += \
    headless/boardgen_main.cpp \
    headless/headlessgame.cpp \
    headless/voxelicons_stub.cpp \
    mapgraph.cpp \
    gamepiece.cpp \
    player.cpp \
    building.cpp \
    AI/reachabilitycalculator.cpp \
    AI/aidecisionmaker.cpp \
    AI/moveenumerator.cpp \
    AI/combatsimulator.cpp

HEADERS += \
    headless/headlessgame.h \
    mapgraph.h \
    gamepiece.h \
    player.h \
    building.h \
    common.h \
    AI/reachabilitycalculator.h \
    AI/aidecisionmaker.h \
    AI/moveenumerator.h \
    AI/combatsimulator.h

RESOURCES += headless/boardgen.qrc

msvc: QMAKE_CXXFLAGS_RELEASE += /O2
