# The File Provider extension that shows host files in Finder (macOS only). It is embedded in
# Moonlight.app/Contents/PlugIns by app.pro and links neither Qt nor the app's libraries.
TEMPLATE = app
TARGET = MoonlightFileProvider
CONFIG += c++17
CONFIG -= qt app_bundle
QT =

include(../globaldefs.pri)

QMAKE_MACOSX_DEPLOYMENT_TARGET = 13.0

CLIPBOARD = $$PWD/../app/streaming/clipboard
INCLUDEPATH += $$CLIPBOARD

OBJECTIVE_SOURCES += extension.mm
SOURCES += $$CLIPBOARD/providertree.cpp
HEADERS += \
    $$CLIPBOARD/providerprotocol.h \
    $$CLIPBOARD/providertree.h

QMAKE_OBJECTIVE_CFLAGS += -fobjc-arc -fapplication-extension
QMAKE_LFLAGS += -fapplication-extension -e _NSExtensionMain
LIBS += -framework Foundation -framework FileProvider -framework UniformTypeIdentifiers

# qmake only makes .app bundles, so the .appex is assembled after linking: the executable, the
# Info.plist with the app's version string, and a signature with the sandbox entitlement, without
# which the system does not load the extension (ad hoc here; scripts/generate-dmg.sh signs again
# with the release identity)
APPEX = $$OUT_PWD/$${TARGET}.appex
system(cp $$PWD/Info.plist $$OUT_PWD/Info.plist)
system(sed -i -e 's/VERSION/$$cat($$PWD/../app/version.txt)/g' $$OUT_PWD/Info.plist)
QMAKE_POST_LINK += \
    rm -rf $$APPEX && \
    mkdir -p $$APPEX/Contents/MacOS && \
    cp $$OUT_PWD/$$TARGET $$APPEX/Contents/MacOS/ && \
    cp $$OUT_PWD/Info.plist $$APPEX/Contents/ && \
    codesign --force --sign - --entitlements $$PWD/fileprovider.entitlements $$APPEX
QMAKE_CLEAN += -r $$APPEX
