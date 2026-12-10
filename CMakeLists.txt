cmake_minimum_required(VERSION 3.13)
project(vibebrowser C)
set(CMAKE_C_STANDARD 11)

include($ENV{VITASDK}/share/vita.cmake REQUIRED)

set(VITA_APP_NAME "VibeBrowser")
set(VITA_TITLEID  "VIBE00001")
set(VITA_VERSION  "01.40")

add_executable(vibebrowser src/main.c)

target_link_libraries(vibebrowser
    vita2d
    SceDisplay_stub SceCtrl_stub
    SceNet_stub SceNetCtl_stub
    SceSysmodule_stub SceKernelThreadMgr_stub
    SceIofilemgr_stub
    SceIme_stub SceCommonDialog_stub
    ScePower_stub
    SceTouch_stub SceRtc_stub SceJpeg_stub
    ScePgf_stub
    SceJpegArm_stub
    m
    curl
    ssl
    crypto
    pthread
    jpeg
    png
    freetype
    z
    zstd
)
vita_create_self(vibebrowser.self vibebrowser)
vita_create_vpk(vibebrowser.vpk ${VITA_TITLEID} vibebrowser.self
    NAME ${VITA_APP_NAME}
    VERSION ${VITA_VERSION}
)
