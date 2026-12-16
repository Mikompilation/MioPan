include(FetchContent)

FetchContent_Declare(
        spdlog
        GIT_REPOSITORY https://github.com/gabime/spdlog.git
        GIT_TAG v1.16.0
)

# Take file names in std::filesystem::path's own string type, so miopan.log opens
# under a user folder with an accent in it.  spdlog turns this back off where
# that type is already a plain std::string.
set(SPDLOG_WCHAR_FILENAMES ON CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(spdlog)