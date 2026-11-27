#pragma once

#include <filesystem>
#include <functional>

namespace dash {

// Progress is -1 while checking the cache, 0 to 100 during transfer, and -2 during extraction.
std::filesystem::path prepareEncoder(std::filesystem::path const& saveDir, std::function<void(int)> progress);

}
