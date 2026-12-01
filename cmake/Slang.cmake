# Finds slangc, or fetches the pinned prebuilt release for the HOST (slangc
# runs at build time, so a cross build such as the Emscripten one still wants
# the build machine's binary). Sets SLANGC_EXE.

include(FetchContent)

set(SLANG_VERSION "2026.17" CACHE STRING "Slang release to fetch when slangc is not installed")

find_program(SLANGC_EXE
    NAMES slangc
    HINTS "$ENV{SLANG_ROOT}/bin" "$ENV{VULKAN_SDK}/bin"
    DOC "Path to the Slang compiler")

if(NOT SLANGC_EXE)
    # Work out which prebuilt archive matches this host.
    set(SLANG_ARCHIVE_EXT "tar.gz")
    if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
        set(SLANG_PLATFORM "macos")
    elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
        set(SLANG_PLATFORM "linux")
    elseif(CMAKE_HOST_WIN32)
        set(SLANG_PLATFORM "windows")
        set(SLANG_ARCHIVE_EXT "zip")
    endif()

    if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
        set(SLANG_ARCH "aarch64")
    elseif(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
        set(SLANG_ARCH "x86_64")
    endif()

    if(NOT SLANG_PLATFORM OR NOT SLANG_ARCH)
        message(FATAL_ERROR
            "slangc not found and there is no prebuilt Slang release for "
            "${CMAKE_HOST_SYSTEM_NAME}/${CMAKE_HOST_SYSTEM_PROCESSOR}.\n"
            "Install Slang from https://github.com/shader-slang/slang/releases and either "
            "put slangc on PATH or set SLANG_ROOT.")
    endif()

    set(SLANG_ASSET "slang-${SLANG_VERSION}-${SLANG_PLATFORM}-${SLANG_ARCH}.${SLANG_ARCHIVE_EXT}")
    # Known-good digests for the pinned release; other hosts download unverified.
    set(SLANG_SHA256_macos_aarch64 "9c374eccbf268768d68c1374e3519771c4d4a0992a2680e901bee72d5f000dd5")
    set(SLANG_EXPECTED_SHA "${SLANG_SHA256_${SLANG_PLATFORM}_${SLANG_ARCH}}")

    message(STATUS "slangc not found - fetching ${SLANG_ASSET}")
    if(SLANG_EXPECTED_SHA)
        FetchContent_Declare(slang_binaries
            URL "https://github.com/shader-slang/slang/releases/download/v${SLANG_VERSION}/${SLANG_ASSET}"
            URL_HASH "SHA256=${SLANG_EXPECTED_SHA}")
    else()
        message(WARNING "No pinned SHA256 for ${SLANG_PLATFORM}-${SLANG_ARCH}; downloading unverified.")
        FetchContent_Declare(slang_binaries
            URL "https://github.com/shader-slang/slang/releases/download/v${SLANG_VERSION}/${SLANG_ASSET}")
    endif()
    FetchContent_MakeAvailable(slang_binaries)

    find_program(SLANGC_EXE
        NAMES slangc
        PATHS "${slang_binaries_SOURCE_DIR}/bin"
        NO_DEFAULT_PATH
        REQUIRED)
endif()

message(STATUS "Using Slang compiler: ${SLANGC_EXE}")
