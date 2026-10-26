QT += widgets dbus network testlib
CONFIG += c++20 console testcase
CONFIG -= app_bundle
TARGET = journal-test
INCLUDEPATH += $$PWD/../src
# The Services page needs most of the application; main.cpp is the test's own.
SOURCES += $$files($$PWD/../src/*.cpp, true)
SOURCES -= $$PWD/../src/main.cpp
SOURCES += $$PWD/journal-test.cpp
HEADERS += $$files($$PWD/../src/*.h, true)
OBJECTS_DIR = obj
MOC_DIR = moc
