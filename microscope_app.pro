QT += core gui widgets serialport network

CONFIG += c++20
CONFIG += link_pkgconfig
CONFIG -= debug_and_release
QMAKE_CFLAGS += -fPIC
QMAKE_CXXFLAGS += -fPIC
QMAKE_LFLAGS += -Wl,--disable-new-dtags
PKGCONFIG += libtiff-4

TARGET = microscope_app
TEMPLATE = app

SRC_DIR = $$PWD/src
APP_DIR = $$SRC_DIR/microscope_app

# QScintilla configuration
QSCI_INCLUDE = /usr/include/x86_64-linux-gnu/qt6/Qsci
QSCI_LIB = /usr/lib/x86_64-linux-gnu
INCLUDEPATH += $$QSCI_INCLUDE
LIBS += -L$$QSCI_LIB -lqscintilla2_qt6

# Build output directories
CONFIG(debug, debug|release) {
    DESTDIR = ./debug
    OBJECTS_DIR = ./debug/.obj
    MOC_DIR = ./debug/.moc
    UI_DIR = ./debug/.ui
    RCC_DIR = ./debug/.rcc
} else {
    DESTDIR = ./release
    OBJECTS_DIR = ./release/.obj
    MOC_DIR = ./release/.moc
    UI_DIR = ./release/.ui
    RCC_DIR = ./release/.rcc
}

# MindVision SDK
MVSDK_INCLUDE = $$SRC_DIR/mindvision_qobject/Include
MVSDK_LIB = $$SRC_DIR/mindvision_qobject/Lib

# Include paths
INCLUDEPATH += \
    $$APP_DIR \
    $$MVSDK_INCLUDE \
    $$SRC_DIR/mindvision_qobject/src \
    $$SRC_DIR/cnc_control_panel_qobject/src \
    $$SRC_DIR/serial_qobject/src \
    $$SRC_DIR/led_controller_qobject/src \
    $$SRC_DIR/color_picker_widget_qobject/src \
    $$SRC_DIR/intensity_chart_qobject/src \
    $$SRC_DIR/mosaic_panel_qobject/src \
    $$SRC_DIR/editor_qobject/src \
    $$SRC_DIR/scan_config_paneL_qobject/src

# Library paths
LIBS += -L$$MVSDK_LIB -lMVSDK
QMAKE_LFLAGS += -Wl,-rpath,$$MVSDK_LIB

# Python + pybind11 headers
PYTHON_BIN = $$PWD/.venv/bin/python
!exists($$PYTHON_BIN): PYTHON_BIN = $$system(command -v python3)
isEmpty(PYTHON_BIN): PYTHON_BIN = python3

PYTHON_REAL = $$system(readlink -f $$PYTHON_BIN)
PYTHON_LIBDIR = $$replace(PYTHON_REAL, /bin/[^/]+$, /lib)
PYTHON_CONFIG = $$PYTHON_REAL-config
!exists($$PYTHON_CONFIG): PYTHON_CONFIG = $$PWD/.venv/bin/python3-config
!exists($$PYTHON_CONFIG): PYTHON_CONFIG = $$system(command -v python3-config)
isEmpty(PYTHON_CONFIG): PYTHON_CONFIG = python3-config

PY_CFLAGS = $$system($$PYTHON_CONFIG --includes 2>/dev/null)
isEmpty(PY_CFLAGS): PY_CFLAGS = $$system($$PYTHON_BIN -c "import sysconfig; print('-I' + sysconfig.get_paths()['include'])")

PY_LDFLAGS = $$system($$PYTHON_CONFIG --embed --ldflags 2>/dev/null)
isEmpty(PY_LDFLAGS): PY_LDFLAGS = $$system($$PYTHON_CONFIG --ldflags 2>/dev/null)
QMAKE_CXXFLAGS += $$PY_CFLAGS
LIBS += $$PY_LDFLAGS

!isEmpty(PYTHON_LIBDIR) {
    QMAKE_LFLAGS += -Wl,-rpath,$$PYTHON_LIBDIR
}

PYBIND11_INCLUDES = $$system($$PYTHON_BIN -m pybind11 --includes 2>/dev/null)
!isEmpty(PYBIND11_INCLUDES) {
    QMAKE_CXXFLAGS += $$PYBIND11_INCLUDES
}

PYSIDE_QT_LIB = $$PWD/.venv/lib/python3.11/site-packages/PySide6/Qt/lib
!exists($$PYSIDE_QT_LIB/libQt6Core.so.6): PYSIDE_QT_LIB = $$PWD/.venv/lib/python3.12/site-packages/PySide6/Qt/lib

exists($$PYSIDE_QT_LIB/libQt6Core.so.6) {
    QMAKE_LFLAGS += -Wl,-rpath,$$PYSIDE_QT_LIB
}

# Preprocessor definitions
DEFINES += MINDVISION_QOBJECT_LIBRARY

# Optional YOLO / TensorRT (nvinfer) + CUDA support.
# Disable explicitly with: qmake6 "CONFIG+=no_yolo" or qmake6 "ENABLE_YOLO=0"
# Enable explicitly with:  qmake6 "CONFIG+=with_yolo" or qmake6 "ENABLE_YOLO=1"
# Default: auto-detect whether TensorRT (NvInferRuntime.h + libnvinfer.so) and CUDA exist.
TENSORRT_INCLUDE = /usr/include/x86_64-linux-gnu
!exists($$TENSORRT_INCLUDE/NvInferRuntime.h): TENSORRT_INCLUDE = /usr/include/aarch64-linux-gnu
!exists($$TENSORRT_INCLUDE/NvInferRuntime.h): TENSORRT_INCLUDE = /usr/include

TENSORRT_LIB = /usr/lib/x86_64-linux-gnu
!exists($$TENSORRT_LIB/libnvinfer.so): TENSORRT_LIB = /usr/lib/aarch64-linux-gnu
!exists($$TENSORRT_LIB/libnvinfer.so): TENSORRT_LIB = /usr/local/lib

CUDA_INCLUDE = /usr/local/cuda/targets/x86_64-linux/include
CUDA_LIB = /usr/local/cuda/targets/x86_64-linux/lib
!exists($$CUDA_INCLUDE/cuda_runtime_api.h): CUDA_INCLUDE = /usr/local/cuda-13.2/targets/x86_64-linux/include
!exists($$CUDA_LIB/libcudart.so): CUDA_LIB = /usr/local/cuda-13.2/targets/x86_64-linux/lib
!exists($$CUDA_INCLUDE/cuda_runtime_api.h): CUDA_INCLUDE = /usr/local/cuda-13.1/targets/x86_64-linux/include
!exists($$CUDA_LIB/libcudart.so): CUDA_LIB = /usr/local/cuda-13.1/targets/x86_64-linux/lib
!exists($$CUDA_INCLUDE/cuda_runtime_api.h): CUDA_INCLUDE = /usr/local/cuda/targets/aarch64-linux/include
!exists($$CUDA_LIB/libcudart.so): CUDA_LIB = /usr/local/cuda/targets/aarch64-linux/lib
!exists($$CUDA_INCLUDE/cuda_runtime_api.h): CUDA_INCLUDE = /usr/local/cuda/include
!exists($$CUDA_LIB/libcudart.so): CUDA_LIB = /usr/local/cuda/lib64

USE_YOLO = 0
!CONFIG(no_yolo):!equals(ENABLE_YOLO, 0):!equals(ENABLE_YOLO, false) {
    CONFIG(with_yolo)|equals(ENABLE_YOLO, 1)|equals(ENABLE_YOLO, true) {
        USE_YOLO = 1
    } else:exists($$TENSORRT_INCLUDE/NvInferRuntime.h):exists($$TENSORRT_LIB/libnvinfer.so):exists($$CUDA_INCLUDE/cuda_runtime_api.h) {
        USE_YOLO = 1
    }
}

equals(USE_YOLO, 1) {
    message("Building microscope_app WITH YOLO/TensorRT (nvinfer) support.")
    DEFINES += MICROSCOPE_ENABLE_YOLO=1
    INCLUDEPATH += $$SRC_DIR/yolo_inference_qobject/src $$TENSORRT_INCLUDE $$CUDA_INCLUDE
    LIBS += -L$$TENSORRT_LIB -lnvinfer -lnvinfer_plugin
    QMAKE_LFLAGS += -Wl,-rpath,$$TENSORRT_LIB
    exists($$CUDA_LIB/libcudart.so) {
        LIBS += -L$$CUDA_LIB -lcudart
        QMAKE_LFLAGS += -Wl,-rpath,$$CUDA_LIB
    } else {
        LIBS += -lcudart
    }
    SOURCES += $$SRC_DIR/yolo_inference_qobject/src/YOLOInferenceWorker.cpp
    HEADERS += $$SRC_DIR/yolo_inference_qobject/src/YOLOInferenceWorker.h
} else {
    message("Building microscope_app WITHOUT YOLO/TensorRT (nvinfer) support.")
    DEFINES += MICROSCOPE_ENABLE_YOLO=0
    CONFIG(debug, debug|release) {
        OBJECTS_DIR = ./debug/.obj_no_yolo
        MOC_DIR = ./debug/.moc_no_yolo
    } else {
        OBJECTS_DIR = ./release/.obj_no_yolo
        MOC_DIR = ./release/.moc_no_yolo
    }
}

# Shared sources
SOURCES += \
    $$APP_DIR/main.cpp \
    $$APP_DIR/MainWindow.cpp \
    $$APP_DIR/FocusMetric.cpp \
    $$APP_DIR/MovingObjectTracker.cpp \
    $$APP_DIR/WaypointPanel.cpp \
    $$APP_DIR/microscope_app_python.cpp \
    $$SRC_DIR/cnc_control_panel_qobject/src/CNCControlPanel.cpp \
    $$SRC_DIR/mosaic_panel_qobject/src/MosaicWidget.cpp \
    $$SRC_DIR/mosaic_panel_qobject/src/MosaicPanel.cpp \
    $$SRC_DIR/intensity_chart_qobject/src/IntensityChart.cpp \
    $$SRC_DIR/intensity_chart_qobject/src/HistogramWidget.cpp \
    $$SRC_DIR/color_picker_widget_qobject/src/ColorPickerWidget.cpp \
    $$SRC_DIR/led_controller_qobject/src/LEDController.cpp \
    $$SRC_DIR/scan_config_paneL_qobject/src/ScanConfigPanel.cpp \
    $$SRC_DIR/editor_qobject/src/PythonScintillaEditor.cpp \
    $$SRC_DIR/mindvision_qobject/src/MindVisionCamera.cpp \
    $$SRC_DIR/mindvision_qobject/src/MindVisionCameraServer.cpp \
    $$SRC_DIR/mindvision_qobject/src/VideoThread.cpp \
    $$SRC_DIR/serial_qobject/src/SerialWorker.cpp

HEADERS += \
    $$APP_DIR/MainWindow.h \
    $$APP_DIR/FocusMetric.h \
    $$APP_DIR/MovingObjectTracker.h \
    $$APP_DIR/WaypointPanel.h \
    $$SRC_DIR/cnc_control_panel_qobject/src/CNCControlPanel.h \
    $$SRC_DIR/mosaic_panel_qobject/src/MosaicWidget.h \
    $$SRC_DIR/mosaic_panel_qobject/src/MosaicPanel.h \
    $$SRC_DIR/intensity_chart_qobject/src/IntensityChart.h \
    $$SRC_DIR/intensity_chart_qobject/src/HistogramWidget.h \
    $$SRC_DIR/color_picker_widget_qobject/src/ColorPickerWidget.h \
    $$SRC_DIR/led_controller_qobject/src/LEDController.h \
    $$SRC_DIR/scan_config_paneL_qobject/src/ScanConfigPanel.h \
    $$SRC_DIR/editor_qobject/src/PythonScintillaEditor.h \
    $$SRC_DIR/mindvision_qobject/src/CameraNetworkProtocol.h \
    $$SRC_DIR/mindvision_qobject/src/MindVisionCamera.h \
    $$SRC_DIR/mindvision_qobject/src/MindVisionCameraServer.h \
    $$SRC_DIR/mindvision_qobject/src/VideoThread.h \
    $$SRC_DIR/mindvision_qobject/src/mindvision_qobject_global.h \
    $$SRC_DIR/serial_qobject/src/SerialWorker.h

FORMS += \
    $$APP_DIR/MainWindow.ui

PY_MODULE_TARGET = $$DESTDIR/_microscope_app_cpp.so
!equals(USE_YOLO, 1) {
    CLEAN_STALE_YOLO_OBJS = $${QMAKE_DEL_FILE} $$OBJECTS_DIR/*YOLOInferenceWorker*.o $$escape_expand(\n\t)
}
PY_MODULE_LINK = \
    $$CLEAN_STALE_YOLO_OBJS \
    $${QMAKE_DEL_FILE} $$PY_MODULE_TARGET $$escape_expand(\n\t)\
    $$QMAKE_CXX $$QMAKE_LFLAGS -shared -o $$PY_MODULE_TARGET $$OBJECTS_DIR/*.o $$LIBS -ltiff /usr/lib/x86_64-linux-gnu/libQt6Widgets.so /usr/lib/x86_64-linux-gnu/libQt6Gui.so /usr/lib/x86_64-linux-gnu/libGLX.so /usr/lib/x86_64-linux-gnu/libOpenGL.so /usr/lib/x86_64-linux-gnu/libQt6SerialPort.so /usr/lib/x86_64-linux-gnu/libQt6Network.so /usr/lib/x86_64-linux-gnu/libQt6Core.so -lpthread -lGLX -lOpenGL

QMAKE_POST_LINK += $$PY_MODULE_LINK
