cmake_minimum_required(VERSION 3.13)
project(vibebrowser C)
set(CMAKE_C_STANDARD 11)

include($ENV{VITASDK}/share/vita.cmake REQUIRED)

set(VITA_APP_NAME "VibeBrowser")
set(VITA_TITLEID  "VIBE00001")
set(VITA_VERSION  "01.40")

# --- 1. Создаем программу ---
add_executable(vibebrowser src/main.c)

# --- 2. Подключаем все библиотеки (в правильном порядке) ---
target_link_libraries(vibebrowser
    vita2d
    curl
    SceDisplay_stub
    SceCtrl_stub
    SceGxm_stub
    SceSharedFb_stub
    SceAppMgr_stub
    SceSysmem_stub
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
    png
    jpeg
    freetype
    ssl
    crypto
    zstd
    pthread
    z
    m
)

# --- 3. Упаковываем в .vpk ---
vita_create_self(vibebrowser.self vibebrowser)
vita_create_vpk(vibebrowser.vpk ${VITA_TITLEID} vibebrowser.self
    NAME ${VITA_APP_NAME}
    VERSION ${VITA_VERSION}
)
