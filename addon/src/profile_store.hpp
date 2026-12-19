#pragma once

#include <depthxr/stereo_params.hpp>

#include <string>

namespace depthxr {

class ProfileStore {
public:
    static std::string get_default_profile_path(const std::string& game_dir);
    static bool load(const std::string& path, StereoSettings& settings);
    static bool save(const std::string& path, const StereoSettings& settings);
};

} // namespace depthxr
