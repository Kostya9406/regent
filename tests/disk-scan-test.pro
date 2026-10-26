QT += widgets testlib
CONFIG += c++20 console testcase
CONFIG -= app_bundle
TARGET = disk-scan-test
INCLUDEPATH += $$PWD/../src
SOURCES += $$PWD/disk-scan-test.cpp \
           $$PWD/../src/core/DiskScan.cpp \
           $$PWD/../src/core/DiskScanParent.cpp \
           $$PWD/../src/core/DiskScanWorker.cpp
OBJECTS_DIR = obj
MOC_DIR = moc
