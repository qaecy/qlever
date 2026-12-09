addLinkAndDiscoverTestNoLibs(QleverTest qlever testUtil cliUtils)
# `EmbeddedEngine` is compiled in as well, to test its busy refusal.
if (SINGLE_TEST_BINARY)
    target_sources(QLeverAllUnitTestsMain PUBLIC
            ${PROJECT_SOURCE_DIR}/src/libqlever/embedded/EmbeddedEngine.cpp)
else ()
    target_sources(QleverTest PRIVATE
            ${PROJECT_SOURCE_DIR}/src/libqlever/embedded/EmbeddedEngine.cpp)
endif ()
addLinkAndDiscoverTestNoLibs(NamedCachedQueryBlobManagerTest qlever testUtil)
