# Unit tests for the clipboard sync client logic: the wire codec, the channel engine and the
# channel itself against a local scripted host, the paste barrier, the shortcut mapper, file
# transfer helpers and the File Provider catalogue and publisher. Not part of the app build;
# run with:
#   qmake6 tests/clipboard && make && ./clipboardtests
QT += testlib network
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

# The channel test runs a real ClipboardChannel against a scripted host over TLS
DEFINES += TEST_DATA_DIR=\\\"$$PWD/data\\\"

SOURCES += \
    tst_clipboard.cpp \
    stubs.cpp \
    $$CLIPBOARD/channel.cpp \
    $$CLIPBOARD/channelengine.cpp \
    $$CLIPBOARD/filetransfer.cpp \
    $$CLIPBOARD/pastebarrier.cpp \
    $$CLIPBOARD/protocol.cpp \
    $$CLIPBOARD/providerpublisher.cpp \
    $$CLIPBOARD/providertree.cpp \
    $$CLIPBOARD/shortcutmapper.cpp \
    $$CLIPBOARD/syncstate.cpp

HEADERS += $$CLIPBOARD/channel.h
