#include "dd/skills/registry.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace dd {
namespace skills {

static std::string read_file(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    return std::string((std::istreambuf_iterator<char>(f)),
                       std::istreambuf_iterator<char>());
}

void Registry::build(const std::vector<Skill>& skills) {
    skills_ = skills;
    by_name_.clear();
    by_category_.clear();
    for (size_t i = 0; i < skills_.size(); ++i) {
        by_name_.emplace(skills_[i].name, i);
        if (!skills_[i].category.empty())
            by_category_.emplace(skills_[i].category, i);
    }
}

const Skill* Registry::find(const std::string& name) const {
    auto it = by_name_.find(name);
    if (it == by_name_.end()) return nullptr;
    return &skills_[it->second];
}

std::vector<std::string> Registry::categories() const {
    std::map<std::string, size_t> counts;
    for (const auto& s : skills_) {
        auto key = s.category.empty() ? std::string("uncategorized") : s.category;
        counts[key]++;
    }
    std::vector<std::string> out;
    for (const auto& [k, v] : counts) out.push_back(k);
    return out;
}

std::map<std::string, size_t> Registry::category_counts() const {
    std::map<std::string, size_t> counts;
    for (const auto& s : skills_) {
        auto key = s.category.empty() ? std::string("uncategorized") : s.category;
        counts[key]++;
    }
    return counts;
}

std::string Registry::view(const std::string& name, const std::string& file) const {
    const Skill* s = find(name);
    if (!s) return {};
    if (file.empty()) return read_file(s->skill_md);
    if (file.find('\0') != std::string::npos) return {};
    const std::filesystem::path rel(file);
    if (rel.is_absolute()) return {};
    std::filesystem::path target = s->skill_dir / rel;
    // Guard: target must stay strictly inside skill_dir (separator boundary + separate error checks).
    std::error_code ec1, ec2, ec3;
    const auto dir = std::filesystem::canonical(s->skill_dir, ec1);
    if (ec1 || dir.empty()) return {};
    const auto tgt = std::filesystem::canonical(target, ec2);
    if (ec2 || tgt.empty()) return {};
    const std::string dstr = dir.string();
    const std::string prefix = (dstr.back() == '/') ? dstr : (dstr + "/");
    const std::string tstr = tgt.string();
    if (tstr != dstr && tstr.rfind(prefix, 0) != 0) return {};
    if (!std::filesystem::is_regular_file(tgt, ec3) || ec3) return {};
    return read_file(tgt);
}

std::string Registry::resolve(const std::string& uri) const {
    const std::string pfx = "skill://";
    if (uri.rfind(pfx, 0) != 0) return {};
    std::string rest = uri.substr(pfx.size());
    auto slash = rest.find('/');
    std::string name = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    std::string file = (slash == std::string::npos) ? "" : rest.substr(slash + 1);
    return view(name, file);
}

}  // namespace skills
}  // namespace dd
