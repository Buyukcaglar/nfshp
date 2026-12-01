#ifndef NFSHP2_BWARE_PLATFORM_PATH_HPP
#define NFSHP2_BWARE_PLATFORM_PATH_HPP

// Absolute paths for every host. The PS Vita names its storage devices with a
// prefix ("ux0:", "app0:") that std::filesystem on newlib does not know as a
// root, so std::filesystem::absolute would put the working directory in front
// of an already complete path. Such a path is returned as it is.
#include <filesystem>
#include <system_error>

namespace hp2::platform {

inline bool HasDevicePrefix(const std::filesystem::path& path)
{
#if defined(__vita__)
    const auto text = path.generic_string();
    const auto colon = text.find(':');
    return colon != std::string::npos && colon > 0 && text.find('/') > colon;
#else
    (void)path;
    return false;
#endif
}

inline std::filesystem::path AbsolutePath(const std::filesystem::path& path)
{
    if (HasDevicePrefix(path)) return path;
    return std::filesystem::absolute(path);
}

inline std::filesystem::path AbsolutePath(const std::filesystem::path& path, std::error_code& error)
{
    error.clear();
    if (HasDevicePrefix(path)) return path;
    return std::filesystem::absolute(path, error);
}

} // namespace hp2::platform

#endif
