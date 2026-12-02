# Etrian Deck: TV + Steam Deck "Wii U" mode. The host server lives in Azahar; the client runs on
# the Deck. See protocol.h for the wire format.

add_library(deckpad STATIC
    net.cpp
    net.h
    protocol.h
    server.cpp
    server.h
)
target_include_directories(deckpad PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(deckpad PUBLIC citra_common PRIVATE citra_zstd)
if (WIN32)
    target_link_libraries(deckpad PUBLIC ws2_32)
endif()

add_executable(deckpad-fakehost fakehost/main.cpp)
target_link_libraries(deckpad-fakehost PRIVATE deckpad)

if (ENABLE_SDL2)
    add_executable(deckpad-client client/main.cpp)
    target_link_libraries(deckpad-client PRIVATE deckpad citra_zstd SDL2::SDL2)
    if (WIN32)
        # A console window keeps the stats/log lines visible while testing on a PC.
        set_target_properties(deckpad-client PROPERTIES WIN32_EXECUTABLE OFF)
    endif()
endif()
