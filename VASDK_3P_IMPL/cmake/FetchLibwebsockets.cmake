# libwebsockets, once, for the cloud clients on desktop, on the OpenSSL that cpp-httplib uses there, and
# curl too but on Windows (Schannel). The clients would build it on mbedTLS, with a wrapper that defines
# OpenSSL's own function names (SSL_CTX_new, X509_free...): linked into one library, one of the two then
# calls the other's functions with its own objects, and crashes. They use the target `websockets` when it exists.
#
# The clients' own mbedTLS build stands on Android (curl is on mbedTLS too), and where nothing else in
# the library uses OpenSSL: without one, or on Windows when cpp-httplib doesn't use it.
#
# Sets VASDK_LIBWEBSOCKETS_ON_OPENSSL when it built it.

set(VASDK_LIBWEBSOCKETS_ON_OPENSSL OFF)
if(ANDROID OR TARGET websockets OR (WIN32 AND NOT VASDK_HTTPLIB_ON_OPENSSL))
    return()
endif()
find_package(OpenSSL QUIET)
if(NOT OPENSSL_FOUND)
    return()
endif()

foreach(_option LWS_WITHOUT_TESTAPPS LWS_WITHOUT_TEST_SERVER LWS_WITHOUT_TEST_CLIENT LWS_WITHOUT_TEST_PING
                LWS_WITH_SSL LWS_WITH_CLIENT LWS_ROLE_WS LWS_ROLE_H1)
    set(${_option} ON CACHE BOOL "" FORCE)
endforeach()
foreach(_option LWS_WITH_SHARED LWS_WITH_MINIMAL_EXAMPLES LWS_WITH_SERVER LWS_WITH_HTTP2 LWS_ROLE_H2 LWS_WITH_MBEDTLS
                LWS_WITH_BORINGSSL LWS_WITH_LIBUV LWS_WITH_LIBEVENT LWS_WITH_LIBEV LWS_WITH_EXPORT_LWSTARGETS)
    set(${_option} OFF CACHE BOOL "" FORCE)
endforeach()
if(APPLE)
    # The certificates it trusts when a client names none: macOS's file, as for curl. An OpenSSL from
    # Homebrew looks in Homebrew's folder, which another Mac doesn't have.
    set(LWS_OPENSSL_CLIENT_CERTS /etc/ssl/cert.pem CACHE PATH "" FORCE)
endif()

fetchcontent_declare(
    libwebsockets
    GIT_REPOSITORY https://github.com/warmcat/libwebsockets.git
    GIT_TAG        v4.5.8   # the clients pin 4.3.3, which OpenSSL 4 (Homebrew's) can't build
    GIT_SHALLOW    TRUE
    ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)   # it asks for less than CMake 4 accepts
fetchcontent_makeavailable(libwebsockets)
unset(CMAKE_POLICY_VERSION_MINIMUM)
set(VASDK_LIBWEBSOCKETS_ON_OPENSSL ON)
if(APPLE)
    # It loads the default above as a folder; macOS has one file
    target_compile_definitions(websockets PRIVATE SSL_CTX_load_verify_dir=SSL_CTX_load_verify_file)
elseif(MSVC)
    target_compile_options(websockets PRIVATE /WX-)   # it makes warnings errors, OpenSSL 3's deprecations among them
endif()
