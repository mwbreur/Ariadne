#include "dd/core/path.hpp"

#include <algorithm>
#include <set>
#include <system_error>

namespace dd {
namespace core {

std::filesystem::path canonical(const std::filesystem::path& p) {
    std::error_code ec;
    auto out = std::filesystem::canonical(p, ec);
    if (ec) throw std::system_error(ec);
    return out;
}

static bool has_excluded_part(const std::filesystem::path& p,
                              const std::filesystem::path& root,
                              const std::vector<std::string>& excluded) {
    std::error_code ec;
    const auto rel = std::filesystem::relative(p, root, ec);
    const std::filesystem::path& check = ec ? p : rel;
    for (const auto& part : check) {
        auto s = part.string();
        if (std::find(excluded.begin(), excluded.end(), s) != excluded.end())
            return true;
    }
    return false;
}

// Iterative DFS with an explicit stack; follows symlinked directories once when enabled.
void walk(const std::filesystem::path& root,
          const std::string& filename,
          const WalkOptions& opts,
          std::function<void(const std::filesystem::path&)> visitor) {
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec) || ec) return;
    const auto root_canon = std::filesystem::canonical(root, ec);
    if (ec) return;

    std::vector<std::filesystem::path> stack{root};
    std::set<std::filesystem::path> visited{root_canon};

    while (!stack.empty()) {
        auto dir = stack.back();
        stack.pop_back();

        std::error_code it_ec;
        for (std::filesystem::directory_iterator it(dir, it_ec), end;
             !it_ec && it != end; it.increment(it_ec)) {
            const auto entry = it->path();
            std::error_code lec;
            auto lt = std::filesystem::symlink_status(entry, lec);
            if (lec) continue;

            const bool is_link = std::filesystem::is_symlink(lt);
            const bool is_dir = !is_link && std::filesystem::is_directory(lt);
            bool link_dir = false;
            if (is_link && opts.follow_symlinks) {
                std::error_code sec;
                auto target = std::filesystem::read_symlink(entry, sec);
                if (!sec) {
                    if (target.is_relative()) target = dir / target;
                    link_dir = std::filesystem::is_directory(target, sec) && !sec;
                }
            }

            if (is_dir || link_dir) {
                std::error_code vec;
                auto canon = std::filesystem::canonical(entry, vec);
                if (vec) continue;
                if (visited.insert(canon).second) {
                    if (!has_excluded_part(entry, root, opts.exclude_parts))
                        stack.push_back(entry);
                }
                continue;
            }

            if (entry.filename() == filename) {
                if (!has_excluded_part(entry, root, opts.exclude_parts))
                    visitor(entry);
            }
        }
    }
}

}  // namespace core
}  // namespace dd
