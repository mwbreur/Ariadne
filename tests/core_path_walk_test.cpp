#include "dd/core/path.hpp"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

int main() {
    namespace fs = std::filesystem;
    const auto unique = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto base = fs::temp_directory_path() / ("ariadne-path-walk-" + unique);
    const auto root = base / "root";
    const auto outside = base / "outside";

    fs::create_directories(root);
    fs::create_directories(outside);
    {
        std::ofstream file(outside / "needle.txt");
        file << "outside target";
    }

    std::error_code link_ec;
    fs::create_directory_symlink(fs::path("../outside"), root / "outside-link", link_ec);
    if (link_ec) {
        fs::remove_all(base);
        std::cerr << "SKIP: directory symlinks unavailable: " << link_ec.message() << '\n';
        return 0;
    }

    std::vector<fs::path> found;
    dd::core::WalkOptions no_follow;
    no_follow.follow_symlinks = false;
    dd::core::walk(root, "needle.txt", no_follow,
                   [&](const fs::path& path) { found.push_back(path); });
    assert(found.empty() && "follow_symlinks=false must not enter linked directories");

    dd::core::WalkOptions follow;
    follow.follow_symlinks = true;
    dd::core::walk(root, "needle.txt", follow,
                   [&](const fs::path& path) { found.push_back(path); });
    assert(found.size() == 1 && "follow_symlinks=true must visit linked directory contents");
    assert(fs::equivalent(found.front(), outside / "needle.txt"));

    fs::remove_all(base);
    std::cout << "core path walk symlink tests passed\n";
    return 0;
}
