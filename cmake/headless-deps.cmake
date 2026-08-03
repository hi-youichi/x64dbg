# The GUI deployment step does not see QtNetwork/QtWebSockets because the GUI
# target does not link those modules. The headless Agent Server does, so deploy
# the headless executable's complete Qt runtime as well.

if(WIN32 AND TARGET Qt5::windeployqt)
    add_custom_command(TARGET headless POST_BUILD
        COMMAND Qt5::windeployqt
            --force
            --no-translations
            --no-compiler-runtime
            --no-system-d3d-compiler
            --no-opengl-sw
            "$<TARGET_FILE:headless>"
        COMMENT "Deploying Qt runtime for headless Agent Server"
    )
endif()
