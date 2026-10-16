# Unit tests for the clipboard sync client logic that has no OS or network dependency:
# the wire codec, the channel engine, the paste barrier, the shortcut mapper and file
# transfer helpers. Not part of the app build; run with:
#   qmake6 tests/clipboard && make && ./clipboardtests
QT += testlib
QT -= gui
CONFIG += console c++17 testcase
CONFIG -= app_bundle
TARGET = clipboardtests

APP = $$PWD/../../app
CLIPBOARD = $$APP/streaming/clipboard

INCLUDEPATH += \
    $$APP \
    $$CLIPBOARD \
    $$PWD/../../moonlight-common-c/moonlight-common-c/src

macx {
    INCLUDEPATH += $$PWD/../../libs/mac/include $$PWD/../../libs/mac/include/SDL2
}
unix:!macx {
    CONFIG += link_pkgconfig
    PKGCONFIG += sdl2
}

SOURCES += \
    tst_clipboard.cpp \
    $$CLIPBOARD/channelengine.cpp \
    $$CLIPBOARD/filetransfer.cpp \
    $$CLIPBOARD/pastebarrier.cpp \
    $$CLIPBOARD/protocol.cpp \
    $$CLIPBOARD/shortcutmapper.cpp \
    $$CLIPBOARD/syncstate.cpp
