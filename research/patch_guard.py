"""Prototype: when the guard refuses a file, the file is asked again without its xz streams, whose rebuilding seldom pays, so that they do not decide for the DEFLATE streams beside them. No change of the format."""
import pathlib
def edit(name, pairs):
    p = pathlib.Path(name); s = p.read_text(encoding="utf-8")
    for a, b in pairs:
        assert s.count(a) == 1, (name, a, s.count(a)); s = s.replace(a, b)
    p.write_text(s, encoding="utf-8")
edit("src/engine/decompose.hpp", [("    std::uint64_t budget_;\n", "    std::uint64_t budget_;\n    bool without_xz_ = false;\n")])
edit("src/engine/decompose.cpp", [
    ("    PACKER_TRY_ASSIGN(const auto kept, recorded(data, c, digest, part, hint, data));\n    if (kept)\n        return *kept;\n", """    const std::size_t before = records_.size();
    PACKER_TRY_ASSIGN(const auto kept, recorded(data, c, digest, part, hint, data));
    if (kept)
        return *kept;
    if (guard_ && !without_xz_ && c.format != "xz" &&
        std::any_of(records_.begin() + static_cast<std::ptrdiff_t>(before), records_.end(), [](const TransformRecord& r) {
            return r.method == "xz-rebuild" && r.note.find("rebuilt") != std::string::npos;
        })) {
        without_xz_ = true;
        budget_ = decomposition_budget(profile_, data.size());
        auto again = recorded(data, c, digest, part, hint, data);
        without_xz_ = false;
        if (!again)
            return std::unexpected(again.error());
        if (*again)
            return **again;
    }
"""),
    ("    if (key.empty() || size < kMinTransformInput ||", "    if (without_xz_ && key == \"xz-rebuild\")\n        return nullptr;\n    if (key.empty() || size < kMinTransformInput ||"),
    ("        if (std::find(out.begin(), out.end(), tf) == out.end())\n            out.push_back(tf);\n    return out;\n", "        if (std::find(out.begin(), out.end(), tf) == out.end() && !(without_xz_ && tf->info().key == \"xz-rebuild\"))\n            out.push_back(tf);\n    return out;\n")])
print("patched: guard")
