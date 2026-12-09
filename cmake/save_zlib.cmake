# CBS save archives use zlib directly; FreeType's optional codecs stay disabled.
include(FetchContent)
set(ZLIB_BUILD_SHARED OFF CACHE BOOL "Disable shared zlib." FORCE)
set(ZLIB_BUILD_STATIC ON CACHE BOOL "Build static zlib for save archives." FORCE)
set(ZLIB_BUILD_TESTING OFF CACHE BOOL "Disable zlib examples/tests." FORCE)
set(ZLIB_INSTALL OFF CACHE BOOL "Do not install the private zlib dependency." FORCE)
# GitHub's release asset first: zlib.net has served a different, wrong file on
# every attempt from the release runners. Both copies must match the hash.
FetchContent_Declare(save_zlib
    URL https://github.com/madler/zlib/releases/download/v1.3.2/zlib-1.3.2.tar.gz
        https://zlib.net/fossils/zlib-1.3.2.tar.gz
    URL_HASH SHA256=bb329a0a2cd0274d05519d61c667c062e06990d72e125ee2dfa8de64f0119d16
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(save_zlib)
