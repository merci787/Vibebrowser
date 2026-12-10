cmake_minimum_required(VERSION 3.13)
project(vibebrowser C)
set(CMAKE_C_STANDARD 11)

include($ENV{VITASDK}/share/vita.cmake REQUIRED)

set(VITA_APP_NAME "VibeBrowser")
set(VITA_TITLEID  "VIBE00001")
set(VITA_VERSION  "01.40")

add_executable(vibebrowser src/main.c)

target_link_libraries(vibebrowser
    # Графика и сеть
    vita2d
    curl
    
    # Системные библиотеки PS Vita
    SceDisplay_stub
    SceCtrl_stub
    SceGxm_stub
    SceNet_stub
    SceNetCtl_stub
    SceSysmodule_stub
    SceKernelThreadMgr_stub
    SceIofilemgr_stub
    SceIme_stub
    SceCommonDialog_stub
    ScePower_stub
    SceTouch_stub
    SceRtc_stub
    SceJpeg_stub
    ScePgf_stub
    SceJpegArm_stub
    
    # Внешние библиотеки (форматы файлов)
    png
    jpeg
    freetype
    
    # Зависимости для curl (безопасность и сжатие)
    ssl
    crypto
    zstd
    pthread
    
    # Базовые математические и сжимающие библиотеки (ДОЛЖНЫ БЫТЬ В КОНЦЕ!)
    z
    m
)

vita_create_self(vibebrowser.self vibebrowser)
vita_create_vpk(vibebrowser.vpk ${VITA_TITLEID} vibebrowser.self
    NAME ${VITA_APP_NAME}
    VERSION ${VITA_VERSION}
)
