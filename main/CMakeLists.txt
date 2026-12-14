# ESP-IDF requires the project's `main` component to live at <project>/main.
# Keep this thin shim here so the VS Code ESP-IDF extension and idf.py keep
# working; the actual application sources live under user/main.
idf_component_register(
    SRCS
        "../user/main/app_main.cpp"
        "../user/main/app/app.cpp"
        "../user/main/board/board_init.cpp"
    INCLUDE_DIRS
        "../user/main"
        "../user/src"
    REQUIRES
        tasks
        service
        bsp
        freertos
)
