// Format policy resolution (D-0041): which of a profile's
// format rules apply to an item, which are overridden, and why.
#pragma once

#include "analysis/identify.hpp"
#include "config/profile.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace packer::engine {

// What rules are matched against. `path` is the item's path in the archive
// ('/' separators; an alternate stream adds ":name"); its last component is
// the name file-name globs see. Without a classification (while scanning,
// before content is read) type: and mime: rules do not match.
struct PolicySubject {
    std::string_view path;
    const analysis::Classification* c = nullptr;
    bool directory = false;
};

enum class RuleAspect : std::uint8_t { inclusion, method, transforms, solid };
std::string_view aspect_name(RuleAspect a) noexcept;
RuleAspect rule_aspect(std::string_view action) noexcept;

bool rule_matches(const config::FormatRule& r, const PolicySubject& s);

// Rule indices in evaluation order: priority, higher first, then list order.
std::vector<std::size_t> evaluation_order(const config::Profile& p);

struct Policy {
    // The rule deciding each aspect, if any matched.
    std::optional<std::size_t> inclusion, method, transforms, solid;
    // Every matching rule in evaluation order; `shadowed_by` names the rule
    // that decided its aspect first.
    struct Match {
        std::size_t rule = 0;
        RuleAspect aspect = RuleAspect::inclusion;
        std::optional<std::size_t> shadowed_by;
    };
    std::vector<Match> matches;

    [[nodiscard]] bool excluded(const config::Profile& p) const;
    // "store", "codec:<key>", or empty (automatic selection).
    [[nodiscard]] std::string forced_method(const config::Profile& p) const;
    // Levels of nested processing allowed below the item's stream: 0 with
    // no_transforms, depth:0, or store; none when no rule limits it.
    [[nodiscard]] std::optional<std::uint32_t> depth_limit(const config::Profile& p) const;
    // The solid group named by a solid:<name> rule, or empty.
    [[nodiscard]] std::string solid_group(const config::Profile& p) const;
};

Policy resolve_policy(const config::Profile& p, const PolicySubject& s);

// The scan callback applying the profile's exclusion rules (the reason is
// the deciding rule); empty when the profile has no exclude rule.
std::function<std::string(std::string_view path, bool directory)> exclusion_rule(const config::Profile& p);

// "rule 3 (*.tmp -> exclude)" with the profile it was inherited from, if any.
std::string describe_rule(const config::Profile& p, std::size_t rule);

// Lines explaining the policy: every matching rule, applied or overridden,
// then the outcome of each aspect.
std::vector<std::string> explain_policy(const config::Profile& p, const PolicySubject& s, const Policy& pol);

} // namespace packer::engine
