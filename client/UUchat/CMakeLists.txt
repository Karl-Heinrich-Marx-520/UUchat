cmake_minimum_required(VERSION 3.19)
project(UUchat LANGUAGES CXX)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Widgets Network Sql)

qt_standard_project_setup()

# qt_standard_project_setup 只开启 AUTOMOC/AUTOUIC，AUTORCC 需要显式打开，
# 否则 res.qrc 不会被 rcc 编译，运行时所有 :/ 资源都加载不到
set(CMAKE_AUTORCC ON)

qt_add_executable(UUchat
    WIN32 MACOSX_BUNDLE
    main.cpp



    logindialog.h
    logindialog.cpp
    logindialog.ui
    registerdialog.h
    registerdialog.cpp
    registerdialog.ui
    res.qrc
    Singleton.h
    httpmgr.h httpmgr.cpp
    chatconnection.h chatconnection.cpp
    chatmessage.h
    chatconversation.h
    localchatstore.h localchatstore.cpp
    friendapplication.h
    friendcontact.h
    desktopui.h desktopui.cpp
    messageview.h messageview.cpp
    workspacepages.h workspacepages.cpp
    chatpage.h chatpage.cpp
    llmclient.h llmclient.cpp
    llmassistant.h llmassistant.cpp
    mainwindow.h mainwindow.cpp mainwindow.ui
    global.h
    config.ini
)

# 构建后把 config.ini 复制到可执行文件目录，确保运行时能读到
# （程序通过 applicationDirPath 读取，不依赖启动终端的工作目录）
add_custom_command(TARGET UUchat POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/config.ini"
        "$<TARGET_FILE_DIR:UUchat>/config.ini"
)

target_link_libraries(UUchat
    PRIVATE
        Qt::Core
        Qt::Widgets
        Qt::Network
        Qt::Sql
)

install(TARGETS UUchat
    BUNDLE  DESTINATION .
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

qt_generate_deploy_app_script(
    TARGET UUchat
    OUTPUT_SCRIPT deploy_script
    NO_UNSUPPORTED_PLATFORM_ERROR
)
install(SCRIPT ${deploy_script})
