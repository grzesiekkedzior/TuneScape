include(../common.pri)
SOURCES += src/main.cpp
win32 {
    QMAKE_TARGET_PRODUCT = TuneScape
    QMAKE_TARGET_DESCRIPTION = TuneScape Internet Radio
}

qnx: target.path = /tmp/$${TARGET}/bin
else: unix:!android: target.path = /opt/$${TARGET}/bin
!isEmpty(target.path): INSTALLS += target
