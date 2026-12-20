#pragma once

#include <depthxr/stereo_params.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace depthxr {

struct ProfileLoad {
    enum class Status { Loaded, Missing, NotJson };
    Status status;
    // Keys whose value had the wrong JSON type. Their settings were left untouched.
    std::vector<std::string> ignored_keys;
};

class ProfileStore {
public:
    // A key that is absent leaves its setting untouched. After a successful load every numeric
    // setting lies inside its range from depthxr::limits.
    static ProfileLoad load(const std::filesystem::path& path, StereoSettings& settings);

    // Replaces the file in one step, so a failed write leaves the previous profile in place.
    static bool save(const std::filesystem::path& path, const StereoSettings& settings);
};

}
