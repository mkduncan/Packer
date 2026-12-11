#include "engine/policy.hpp"

#include "filesystem/scan.hpp"

#include <algorithm>
#include <format>

namespace packer::engine {

std::string_view aspect_name(RuleAspect a) noexcept {
    switch (a) {
    case RuleAspect::inclusion:
        return "inclusion";
    case RuleAspect::method:
        return "method";
    case RuleAspect::transforms:
        return "transforms";
    case RuleAspect::solid:
        return "solid group";
    }
    return "?";
}

RuleAspect rule_aspect(std::string_view action) noexcept {
    if (action == "exclude" || action == "include")
        return RuleAspect::inclusion;
    if (action == "no_transforms" || action.starts_with("depth:"))
        return RuleAspect::transforms;
    if (action.starts_with("solid:"))
        return RuleAspect::solid;
    return RuleAspect::method; // auto, store, codec:<key>
}

bool rule_matches(const config::FormatRule& r, const PolicySubject& s) {
    const std::string_view pat = r.pattern;
    const auto slash = s.path.rfind('/');
    const std::string_view name = slash == std::string_view::npos ? s.path : s.path.substr(slash + 1);
    if (pat.starts_with("path:"))
        return fs::glob_match(pat.substr(5), s.path);
    if (pat.starts_with("dir:")) {
        // The directory itself, or any directory above the item.
        const std::string_view g = pat.substr(4);
        if (s.directory && fs::glob_match(g, name))
            return true;
        std::size_t start = 0;
        for (std::size_t end = 0; (end = s.path.find('/', start)) != std::string_view::npos; start = end + 1)
            if (fs::glob_match(g, s.path.substr(start, end - start)))
                return true;
        return false;
    }
    if (pat.starts_with("type:")) {
        if (!s.c)
            return false;
        const std::string_view t = pat.substr(5);
        const bool is_zip_container = s.c->base_format == "zip" || s.c->base_format == "ooxml" ||
                                      s.c->base_format == "odf" || s.c->base_format == "jar" ||
                                      s.c->base_format == "apk" || s.c->base_format == "epub";
        return t == s.c->format || t == s.c->base_format || (t == "zip" && is_zip_container) ||
               t == analysis::category_name(s.c->category) || t == analysis::content_group(*s.c);
    }
    if (pat.starts_with("mime:"))
        return s.c && fs::glob_match(pat.substr(5), s.c->mime);
    return fs::glob_match(pat, name);
}

std::vector<std::size_t> evaluation_order(const config::Profile& p) {
    std::vector<std::size_t> order(p.format_rules.size());
    for (std::size_t i = 0; i < order.size(); ++i)
        order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return p.format_rules[a].priority > p.format_rules[b].priority;
    });
    return order;
}

Policy resolve_policy(const config::Profile& p, const PolicySubject& s) {
    Policy pol;
    for (const std::size_t i : evaluation_order(p)) {
        const auto& r = p.format_rules[i];
        if (!rule_matches(r, s))
            continue;
        const RuleAspect a = rule_aspect(r.action);
        std::optional<std::size_t>* slot = a == RuleAspect::inclusion    ? &pol.inclusion
                                           : a == RuleAspect::method     ? &pol.method
                                           : a == RuleAspect::transforms ? &pol.transforms
                                                                         : &pol.solid;
        Policy::Match m{i, a, *slot};
        if (!*slot)
            *slot = i;
        pol.matches.push_back(m);
    }
    return pol;
}

bool Policy::excluded(const config::Profile& p) const {
    return inclusion && p.format_rules[*inclusion].action == "exclude";
}

std::string Policy::forced_method(const config::Profile& p) const {
    if (!method)
        return {};
    const auto& a = p.format_rules[*method].action;
    return a == "store" || a.starts_with("codec:") ? a : std::string();
}

std::optional<std::uint32_t> Policy::depth_limit(const config::Profile& p) const {
    if (transforms) {
        const auto& a = p.format_rules[*transforms].action;
        if (a == "no_transforms")
            return 0u;
        return static_cast<std::uint32_t>(std::stoul(a.substr(6)));
    }
    if (forced_method(p) == "store")
        return 0u;
    return std::nullopt;
}

std::string Policy::solid_group(const config::Profile& p) const {
    return solid ? p.format_rules[*solid].action.substr(6) : std::string();
}

std::function<std::string(std::string_view, bool)> exclusion_rule(const config::Profile& p) {
    if (std::none_of(p.format_rules.begin(), p.format_rules.end(),
                     [](const auto& r) { return r.action == "exclude"; }))
        return {};
    return [&p](std::string_view path, bool directory) {
        const Policy pol = resolve_policy(p, {path, nullptr, directory});
        return pol.excluded(p) ? describe_rule(p, *pol.inclusion) : std::string();
    };
}

std::string describe_rule(const config::Profile& p, std::size_t rule) {
    const auto& r = p.format_rules[rule];
    std::string s = std::format("rule {} ({} -> {}", rule + 1, r.pattern, r.action);
    if (r.priority)
        s += std::format(", priority {}", r.priority);
    if (!r.inherited_from.empty())
        s += ", from profile '" + r.inherited_from + "'";
    return s + ")";
}

std::vector<std::string> explain_policy(const config::Profile& p, const PolicySubject& s, const Policy& pol) {
    std::vector<std::string> out;
    if (pol.matches.empty())
        out.push_back("no rule matches");
    for (const auto& m : pol.matches) {
        std::string line = describe_rule(p, m.rule) + ": ";
        if (m.shadowed_by)
            line += std::format("overridden: {} decides the {} first", describe_rule(p, *m.shadowed_by),
                                aspect_name(m.aspect));
        else
            line += std::format("applies ({})", aspect_name(m.aspect));
        out.push_back(std::move(line));
    }
    if (pol.excluded(p)) {
        out.push_back(s.directory ? "outcome: excluded from the archive with everything below it"
                                  : "outcome: excluded from the archive");
        return out;
    }
    out.push_back("inclusion: archived");
    const std::string m = pol.forced_method(p);
    out.push_back("method: " + (m.empty()      ? std::string("automatic selection among the profile's codecs")
                                : m == "store" ? std::string("stored without compression")
                                               : "codec " + m.substr(6)));
    const auto depth = pol.depth_limit(p);
    out.push_back("transforms: " + (!depth        ? std::format("as the profile allows (nesting depth {})",
                                                                p.resources.max_nesting_depth)
                                    : *depth == 0 ? std::string("none")
                                                  : std::format("at most {} nested level(s)", *depth)));
    const std::string g = pol.solid_group(p);
    out.push_back("solid group: " +
                  (!g.empty()               ? "'" + g + "'"
                   : !p.solid.group_by_type ? std::string("all items together")
                   : s.c ? "the content group '" + std::string(analysis::content_group(*s.c)) + "'"
                         : std::string("the item's content group (known once the file is read)")));
    if (!s.c)
        out.push_back("type: and mime: rules are not evaluated without the file's content");
    return out;
}

} // namespace packer::engine
