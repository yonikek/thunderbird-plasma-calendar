cmake_minimum_required(VERSION 3.21)

# The VERSION file is the single source of truth for the release version. It
# feeds the CMake project version, the Plasma plugin metadata, the XPI's
# manifest.json and the Nix package. See docs/DEVELOPMENT.md.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" TBCAL_VERSION LIMIT_COUNT 1)
if(NOT TBCAL_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "VERSION must contain MAJOR.MINOR.PATCH, found '${TBCAL_VERSION}'")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")

project(thunderbird-plasma-calendar VERSION ${TBCAL_VERSION} LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(ECM 6.0 REQUIRED NO_MODULE)
set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH})
include(KDEInstallDirs)
include(KDECMakeSettings)
include(KDECompilerSettings NO_POLICY_SCOPE)
include(ECMQmlModule)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core DBus Qml)

# The QML module has no extra QML subdirectories, so the stricter qmldir
# behaviour is safe. The policy only exists in Qt 6.8 and later.
if(QT_KNOWN_POLICY_QTP0004)
    qt_policy(SET QTP0004 NEW)
endif()

find_package(KF6CoreAddons 6.0 CONFIG REQUIRED)
find_package(KF6Declarative 6.0 CONFIG REQUIRED)
find_package(KF6Config 6.0 CONFIG REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

# Files generated at configure time (currently the plugin metadata, which
# carries the project version). The directory is on the include path of every
# target that compiles the plugin, because moc resolves Q_PLUGIN_METADATA(FILE)
# through it.
set(TBCAL_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/thunderbirdcalendarplugin.json.in
    ${TBCAL_GENERATED_DIR}/thunderbirdcalendarplugin.json
    @ONLY
)

include(CTest)
# The Plasma provider, also compiled into its test.
set(TBCAL_PROVIDER_SOURCES
    src/calendareventplugin.cpp
    src/calendareventplugin.h
    src/provider/applyview.cpp
    src/provider/cachereader.cpp
    src/provider/emission.cpp
    src/provider/eventconversion.cpp
    src/provider/loading.cpp
    src/provider/revisions.cpp
)

if(BUILD_TESTING)
    add_executable(thunderbird-calendar-floating-time-test tests/floating-time.cpp)
    target_link_libraries(thunderbird-calendar-floating-time-test PRIVATE Qt6::Core)
    add_test(NAME thunderbird-calendar-floating-time-london
        COMMAND thunderbird-calendar-floating-time-test)
    set_tests_properties(thunderbird-calendar-floating-time-london PROPERTIES
        ENVIRONMENT "TZ=Europe/London")
    add_test(NAME thunderbird-calendar-floating-time-new-york
        COMMAND thunderbird-calendar-floating-time-test)
    set_tests_properties(thunderbird-calendar-floating-time-new-york PROPERTIES
        ENVIRONMENT "TZ=America/New_York")
    add_test(NAME thunderbird-calendar-floating-time-tokyo
        COMMAND thunderbird-calendar-floating-time-test)
    set_tests_properties(thunderbird-calendar-floating-time-tokyo PROPERTIES
        ENVIRONMENT "TZ=Asia/Tokyo")
    add_test(NAME thunderbird-calendar-floating-time-lord-howe
        COMMAND thunderbird-calendar-floating-time-test)
    set_tests_properties(thunderbird-calendar-floating-time-lord-howe PROPERTIES
        ENVIRONMENT "TZ=Australia/Lord_Howe")

    add_executable(thunderbird-calendar-cache-retry-test tests/cache-retry.cpp)
    target_link_libraries(thunderbird-calendar-cache-retry-test PRIVATE Qt6::Core)
    add_test(NAME thunderbird-calendar-cache-retry
        COMMAND thunderbird-calendar-cache-retry-test)

    add_executable(thunderbird-calendar-visibility-test tests/calendar-visibility.cpp)
    target_link_libraries(thunderbird-calendar-visibility-test PRIVATE Qt6::Core)
    add_test(NAME thunderbird-calendar-visibility
        COMMAND thunderbird-calendar-visibility-test)

    add_executable(thunderbird-calendar-revision-chain-test tests/revision-chain.cpp)
    target_link_libraries(thunderbird-calendar-revision-chain-test PRIVATE Qt6::Core)
    add_test(NAME thunderbird-calendar-revision-chain
        COMMAND thunderbird-calendar-revision-chain-test)

    add_executable(thunderbird-calendar-journal-replay-test tests/journal-replay.cpp)
    target_link_libraries(thunderbird-calendar-journal-replay-test PRIVATE Qt6::Core)
    add_test(NAME thunderbird-calendar-journal-replay
        COMMAND thunderbird-calendar-journal-replay-test)

    # Runs the real Plasma provider against temporary cache files. It needs no
    # D-Bus session; envelopes are delivered by invoking the provider's slot.
    add_executable(thunderbird-calendar-plugin-stale-test
        tests/plugin-stale-transitions.cpp
        ${TBCAL_PROVIDER_SOURCES}
    )
    target_include_directories(thunderbird-calendar-plugin-stale-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${TBCAL_GENERATED_DIR}
    )
    target_link_libraries(thunderbird-calendar-plugin-stale-test PRIVATE
        Qt6::Core
        Qt6::DBus
        KF6::CalendarEvents
        KF6::ConfigCore
    )
    add_test(NAME thunderbird-calendar-plugin-stale-transitions
        COMMAND thunderbird-calendar-plugin-stale-test)

    add_executable(thunderbird-calendar-config-model-test
        tests/calendar-config-model.cpp
        src/calendarconfigmodel.cpp
        src/calendarconfigmodel.h
    )
    target_include_directories(thunderbird-calendar-config-model-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(thunderbird-calendar-config-model-test PRIVATE
        Qt6::Core
        Qt6::DBus
        Qt6::Qml
        KF6::ConfigCore
    )
    add_test(NAME thunderbird-calendar-config-model
        COMMAND thunderbird-calendar-config-model-test)

    add_executable(thunderbird-calendar-plugin-version-test tests/plugin-version.cpp)
    target_link_libraries(thunderbird-calendar-plugin-version-test PRIVATE Qt6::Core)
    add_test(NAME thunderbird-calendar-plugin-version
        COMMAND thunderbird-calendar-plugin-version-test
                $<TARGET_FILE:thunderbirdcalendar> ${PROJECT_VERSION} ${CMAKE_CURRENT_SOURCE_DIR}/src)

    set_tests_properties(
        thunderbird-calendar-floating-time-london
        thunderbird-calendar-floating-time-new-york
        thunderbird-calendar-floating-time-tokyo
        thunderbird-calendar-floating-time-lord-howe
        thunderbird-calendar-cache-retry
        thunderbird-calendar-visibility
        thunderbird-calendar-revision-chain
        thunderbird-calendar-journal-replay
        thunderbird-calendar-plugin-stale-transitions
        thunderbird-calendar-config-model
        thunderbird-calendar-plugin-version
        PROPERTIES LABELS qt)

    # Extension tests (Node.js, no Thunderbird needed). Every tests/*.cjs file
    # is registered, so a new test cannot be forgotten.
    find_program(NODE_EXECUTABLE NAMES node nodejs)
    if(NODE_EXECUTABLE)
        file(GLOB TBCAL_EXTENSION_TESTS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cjs)
        foreach(script IN LISTS TBCAL_EXTENSION_TESTS)
            get_filename_component(name ${script} NAME_WE)
            add_test(NAME thunderbird-calendar-extension-${name}
                COMMAND ${NODE_EXECUTABLE} ${script})
            set_tests_properties(thunderbird-calendar-extension-${name} PROPERTIES
                TIMEOUT 120 LABELS extension)
        endforeach()
    else()
        message(WARNING "Node.js not found: the extension tests are not registered with CTest")
    endif()

    # Names shared by the QML page, the model, the provider, the host and the
    # extension, which no compiler checks.
    add_test(NAME thunderbird-calendar-contract
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/contract.py
                ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(thunderbird-calendar-contract PROPERTIES TIMEOUT 60 LABELS extension)

    # The XPI is built by the default target; this checks that it carries the
    # version from the VERSION file and the current extension sources.
    add_test(NAME thunderbird-calendar-xpi
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/xpi-version.py
                ${CMAKE_CURRENT_BINARY_DIR}/thunderbird-plasma-calendar.xpi
                ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(thunderbird-calendar-xpi PROPERTIES TIMEOUT 60 LABELS extension)

    # Native-host tests (Python): they drive the real host binary over native
    # messaging, each in a private cache and runtime directory.
    file(GLOB TBCAL_HOST_TESTS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/native-host-*.py)
    find_program(DBUS_RUN_SESSION_EXECUTABLE dbus-run-session)
    find_program(DBUS_MONITOR_EXECUTABLE dbus-monitor)
    find_program(DBUS_SEND_EXECUTABLE dbus-send)
    foreach(script IN LISTS TBCAL_HOST_TESTS)
        get_filename_component(name ${script} NAME_WE)
        set(timeout 120)
        if(name STREQUAL "native-host-event-deltas")
            # Needs its own D-Bus session and the monitoring tools.
            if(NOT (DBUS_RUN_SESSION_EXECUTABLE AND DBUS_MONITOR_EXECUTABLE AND DBUS_SEND_EXECUTABLE))
                message(WARNING "dbus-run-session, dbus-monitor or dbus-send not found: "
                                "${name} is not registered with CTest")
                continue()
            endif()
            set(timeout 600) # includes the 50,000-event performance fixture
        endif()
        add_test(NAME thunderbird-calendar-${name}
            COMMAND ${Python3_EXECUTABLE} ${script} $<TARGET_FILE:thunderbird-calendar-native-host>)
        set_tests_properties(thunderbird-calendar-${name} PROPERTIES
            TIMEOUT ${timeout} LABELS native-host)
    endforeach()
endif()

add_executable(thunderbird-calendar-native-host
    src/nativehost.cpp
    src/host/announce.cpp
    src/host/cachestore.cpp
    src/host/exportoptions.cpp
    src/host/framing.cpp
    src/host/requests.cpp
)
target_link_libraries(thunderbird-calendar-native-host PRIVATE Qt6::Core Qt6::DBus)
install(TARGETS thunderbird-calendar-native-host RUNTIME DESTINATION ${KDE_INSTALL_BINDIR})

# Mozilla native-messaging host manifest. The absolute path is embedded at build
# time so the manifest remains valid in an immutable Nix store.
set(THUNDERBIRD_CALENDAR_HOST_PATH "${CMAKE_INSTALL_FULL_BINDIR}/thunderbird-calendar-native-host")
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/native-messaging-host.json.in
    ${CMAKE_CURRENT_BINARY_DIR}/org.kde.plasma.thunderbird_calendar.json
    @ONLY
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/org.kde.plasma.thunderbird_calendar.json
    DESTINATION ${KDE_INSTALL_DATADIR}/mozilla/native-messaging-hosts)

# Plasma 6 CalendarEvents provider. This is discovered by EventPluginsManager
# from the plasmacalendarplugins KPlugin namespace.
kcoreaddons_add_plugin(thunderbirdcalendar
    SOURCES ${TBCAL_PROVIDER_SOURCES} src/plasmalogging.h
    INSTALL_NAMESPACE "plasmacalendarplugins"
)
target_include_directories(thunderbirdcalendar PRIVATE ${TBCAL_GENERATED_DIR})
target_link_libraries(thunderbirdcalendar PRIVATE
    Qt6::Core
    Qt6::DBus
    KF6::CalendarEvents
    KF6::ConfigCore
)

# QML settings module for choosing which Thunderbird calendars appear in the
# Digital Clock calendar popup.
ecm_add_qml_module(thunderbirdcalendarconfig
    URI org.kde.ThunderbirdCalendarPlugin
    VERSION 1.0
    QML_FILES src/ThunderbirdCalendarConfig.qml
    SOURCES src/calendarconfigmodel.cpp src/calendarconfigmodel.h
    GENERATE_PLUGIN_SOURCE
)
target_include_directories(thunderbirdcalendarconfig PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(thunderbirdcalendarconfig PRIVATE
    Qt6::Core
    Qt6::DBus
    Qt6::Qml
    KF6::ConfigCore
)
ecm_finalize_qml_module(thunderbirdcalendarconfig)

# EventPluginsManager resolves the config UI relative to the CalendarEvents
# plugin shared object, so install a file copy alongside that plugin as well.
install(FILES src/ThunderbirdCalendarConfig.qml
    DESTINATION ${KDE_INSTALL_PLUGINDIR}/plasmacalendarplugins)

# Build an installable Thunderbird XPI using only Python's standard library.
set(THUNDERBIRD_XPI ${CMAKE_CURRENT_BINARY_DIR}/thunderbird-plasma-calendar.xpi)
add_custom_command(
    OUTPUT ${THUNDERBIRD_XPI}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/build-xpi.py
            --source ${CMAKE_CURRENT_SOURCE_DIR}/extension
            --output ${THUNDERBIRD_XPI}
            --version ${PROJECT_VERSION}
    DEPENDS
        VERSION
        tools/build-xpi.py
        extension/manifest.json
        extension/background.js
        extension/settings.js
        extension/options/options.html
        extension/options/options.css
        extension/options/options.js
        extension/experiments/schema.json
        extension/experiments/implementation.js
        extension/experiments/calendarstate.js
        extension/experiments/observers.js
        extension/experiments/reading.js
        extension/experiments/serialization.js
        extension/icons/calendar.png
    VERBATIM
)
add_custom_target(thunderbird-extension ALL DEPENDS ${THUNDERBIRD_XPI})

# The smoke test needs a Thunderbird to run, so it is registered only on request:
# cmake -DTBCAL_SMOKE_TEST_THUNDERBIRD=/usr/bin/thunderbird
set(TBCAL_SMOKE_TEST_THUNDERBIRD "" CACHE FILEPATH
    "Thunderbird executable for the smoke test; empty leaves the test out")
if(BUILD_TESTING AND TBCAL_SMOKE_TEST_THUNDERBIRD)
    add_test(NAME thunderbird-calendar-smoke
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/thunderbird-smoke.py
                --thunderbird ${TBCAL_SMOKE_TEST_THUNDERBIRD}
                --host $<TARGET_FILE:thunderbird-calendar-native-host>
                --xpi ${THUNDERBIRD_XPI})
    set_tests_properties(thunderbird-calendar-smoke PROPERTIES LABELS thunderbird TIMEOUT 600)
endif()
install(FILES ${THUNDERBIRD_XPI}
    DESTINATION ${KDE_INSTALL_DATADIR}/thunderbird-plasma-calendar)

include(FeatureSummary)
feature_summary(WHAT REQUIRED_PACKAGES_NOT_FOUND FATAL_ON_MISSING_REQUIRED_PACKAGES)
