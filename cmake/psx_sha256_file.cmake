include_guard(GLOBAL)

# Host utility only: both guest execution profiles retain exactly the same
# file identity. No OpenSSL installation is required for a portable build.
function(psxrecomp_sha256_file target)
    target_sources(${target} PRIVATE
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/src/psx_sha256_file.cpp")
    target_include_directories(${target} PRIVATE
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../runtime/include")
    if(WIN32)
        target_link_libraries(${target} PRIVATE bcrypt)
    else()
        find_package(OpenSSL QUIET COMPONENTS Crypto)
        # A sysroot build (portable cmake-clang pack) must not pick up the
        # host's OpenSSL: pkg-config reports /usr/include, which the compiler
        # resolves inside the sysroot, and a host libcrypto would leak into a
        # binary meant to run on other systems. Use the portable hash instead.
        set(_psx_sha256_use_openssl FALSE)
        if(TARGET OpenSSL::Crypto)
            set(_psx_sha256_use_openssl TRUE)
            if(CMAKE_SYSROOT)
                file(REAL_PATH "${CMAKE_SYSROOT}" _psx_sysroot)
                file(REAL_PATH "${OPENSSL_INCLUDE_DIR}" _psx_ossl_inc)
                string(FIND "${_psx_ossl_inc}/" "${_psx_sysroot}/" _psx_at)
                if(NOT _psx_at EQUAL 0)
                    set(_psx_sha256_use_openssl FALSE)
                endif()
            endif()
        endif()
        if(_psx_sha256_use_openssl)
            target_compile_definitions(${target} PRIVATE PSX_SHA256_FILE_OPENSSL=1)
            target_link_libraries(${target} PRIVATE OpenSSL::Crypto)
        endif()
    endif()
endfunction()
