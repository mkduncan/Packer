#include "gui/views.hpp"

#include "archive/format.hpp"
#include "archive/recovery.hpp"
#include "core/build_info.hpp"
#include "core/notices.hpp"
#include "core/system_info.hpp"
#include "gui/i18n.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <format>
#include <imgui.h>
#include <imgui_internal.h> // DockBuilder (default layout)
#include <implot.h>
#include <thread>

namespace packer::gui {
namespace {

ThemePalette& active_palette() {
    static ThemePalette p = theme_palette("dark");
    return p;
}
ImVec4 to_imvec(ColorRgba c) noexcept {
    return ImVec4(c.r, c.g, c.b, c.a);
}
ImVec4 col_success() noexcept {
    return to_imvec(active_palette().success);
}
ImVec4 col_warning() noexcept {
    return to_imvec(active_palette().warning);
}
ImVec4 col_error() noexcept {
    return to_imvec(active_palette().error);
}
ImVec4 col_info() noexcept {
    return to_imvec(active_palette().info);
}
ImVec4 col_muted() noexcept {
    return to_imvec(active_palette().muted);
}

// Items exclusion rules left out (a folder once, with everything below it).
void excluded_list(const std::vector<fs::ScanExclusion>& v, const char* label) {
    if (v.empty())
        return;
    const std::string head = std::format("{} ({})###excluded", label, v.size());
    if (!ImGui::TreeNode(head.c_str()))
        return;
    ImGuiListClipper clip;
    clip.Begin(static_cast<int>(v.size()));
    while (clip.Step())
        for (int k = clip.DisplayStart; k < clip.DisplayEnd; ++k) {
            const auto& x = v[static_cast<std::size_t>(k)];
            ImGui::BulletText("%s%s  (%s)", x.path.c_str(), x.directory ? T("/ and everything below it") : "",
                              x.reason.c_str());
        }
    ImGui::TreePop();
}

void help_marker(const char* text) {
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

bool path_input(const char* label, std::filesystem::path& p) {
    std::string s = utf8_from_path(p);
    char buf[4096];
    const auto n = std::min(s.size(), sizeof(buf) - 1);
    std::copy_n(s.data(), n, buf);
    buf[n] = 0;
    if (ImGui::InputText(label, buf, sizeof(buf))) {
        p = path_from_utf8(buf);
        return true;
    }
    return false;
}

const char* type_label(archive::EntryType t) {
    switch (t) {
    case archive::EntryType::file:
        return T("file");
    case archive::EntryType::directory:
        return T("folder");
    case archive::EntryType::symlink:
        return T("link");
    case archive::EntryType::hardlink:
        return T("hard link");
    case archive::EntryType::special:
        return T("special");
    }
    return "?";
}

// Local-time formatting through the C runtime: std::chrono time zones would
// load the system ICU DLL, which the static-link policy does not allow.
std::string local_time(std::int64_t unix_seconds, const char* fmt) {
    const std::time_t t = static_cast<std::time_t>(unix_seconds);
    std::tm tm{};
#if defined(_WIN32)
    if (localtime_s(&tm, &t) != 0)
        return "-";
#else
    if (!localtime_r(&t, &tm))
        return "-";
#endif
    char buf[64];
    return std::strftime(buf, sizeof(buf), fmt, &tm) ? std::string(buf) : std::string("-");
}

std::string time_label(const std::optional<std::int64_t>& ns) {
    if (!ns)
        return "-";
    const std::int64_t s = *ns >= 0 ? *ns / 1'000'000'000 : -((-*ns + 999'999'999) / 1'000'000'000);
    return local_time(s, "%Y-%m-%d %H:%M");
}

void progress_panel(Model& m, JobKind kind) {
    const JobStatus s = m.status(kind);
    if (s.kind == JobKind::none)
        return;
    ImGui::SeparatorText(T("Progress"));
    const std::string overlay = s.fraction >= 0 ? std::format("{:.1f}%", s.fraction * 100.0)
                                                : std::string(engine::job_phase_name(s.phase));
    ImGui::ProgressBar(s.fraction >= 0 ? static_cast<float>(s.fraction)
                                       : -1.0f * static_cast<float>(ImGui::GetTime()),
                       ImVec2(-1, 0), overlay.c_str());
    ImGui::Text("%s: %s", T("Phase"), engine::job_phase_name(s.phase));
    ImGui::Text("%s / %s   %s/s   %s %s   %s %s", format_bytes(s.done_bytes).c_str(),
                format_bytes(s.total_bytes).c_str(),
                format_bytes(static_cast<std::uint64_t>(s.throughput)).c_str(), T("elapsed"),
                format_duration(s.elapsed).c_str(), T("remaining"),
                s.eta_seconds ? format_duration(*s.eta_seconds).c_str() : "-");
    if (s.output_bytes)
        ImGui::Text("%s: %s", T("Output so far"), format_bytes(s.output_bytes).c_str());
    if (s.warnings || s.errors)
        ImGui::Text("%s: %llu  %s: %llu", T("Warnings"), static_cast<unsigned long long>(s.warnings),
                    T("Errors"), static_cast<unsigned long long>(s.errors));
    if (!s.item.empty())
        ImGui::TextWrapped("%s", s.item.c_str());
    if (ImGui::Button(T("Cancel")))
        m.cancel_job(s.id);
    const auto queued = m.jobs().size() - 1;
    if (queued) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", std::format("{} {}", queued, T("more in the Jobs panel")).c_str());
    }
}

// Controls for a codec's parameters, derived from its ParamSpecs.
void param_controls(const MethodInfo& info, std::vector<std::int64_t>& values) {
    for (std::size_t i = 0; i < info.params.size() && i < values.size(); ++i) {
        const auto& ps = info.params[i];
        ImGui::PushID(static_cast<int>(i));
        int v = static_cast<int>(values[i]);
        const std::string label = std::string(ps.label);
        if (!ps.choices.empty()) {
            const int n = static_cast<int>(ps.choices.size());
            const std::string choice =
                v >= 0 && v < n ? std::string(ps.choices[static_cast<std::size_t>(v)]) : "?";
            if (ImGui::BeginCombo(label.c_str(), choice.c_str())) {
                for (int c = 0; c < n; ++c)
                    if (ImGui::Selectable(std::string(ps.choices[static_cast<std::size_t>(c)]).c_str(),
                                          c == v))
                        values[i] = c;
                ImGui::EndCombo();
            }
        } else if (ps.min == 0 && ps.max == 1) {
            bool b = v != 0;
            if (ImGui::Checkbox(label.c_str(), &b))
                values[i] = b ? 1 : 0;
        } else if (ImGui::SliderInt(label.c_str(), &v, static_cast<int>(ps.min), static_cast<int>(ps.max),
                                    ps.general && v == ps.def              ? T("by content")
                                    : v == 0 && ps.def == 0 && ps.min == 0 ? T("automatic")
                                                                           : "%d",
                                    ImGuiSliderFlags_AlwaysClamp)) {
            values[i] = v;
        }
        help_marker(std::string(ps.help).c_str());
        ImGui::PopID();
    }
}

void codec_controls(Model& m, UiState& ui) {
    const auto& reg = Registry::instance();
    std::string preview = m.codec.empty() ? T("Enabled codecs (profile)") : m.codec;
    if (ImGui::BeginCombo(T("Codec"), preview.c_str())) {
        if (ImGui::Selectable(T("Enabled codecs (profile)"), m.codec.empty()))
            m.select_codec("");
        if (ImGui::Selectable("store", m.codec == "store"))
            m.select_codec("store");
        for (const auto& e : reg.methods()) {
            if (!e.block || e.info.kind != MethodKind::codec || e.info.key == "store")
                continue;
            const bool available = e.availability == Availability::available;
            ImGui::BeginDisabled(!available);
            const std::string label = std::string(e.info.key) + " - " + std::string(e.info.display_name);
            if (ImGui::Selectable(label.c_str(), m.codec == e.info.key))
                m.select_codec(std::string(e.info.key));
            ImGui::EndDisabled();
            if (ImGui::BeginItemTooltip()) {
                ImGui::Text("%s (%s)", std::string(e.info.family).c_str(),
                            std::string(e.info.library_version).c_str());
                if (!available)
                    ImGui::TextUnformatted(std::string(e.unavailable_reason).c_str());
                else
                    ImGui::TextUnformatted(std::string(e.info.suitable_for).c_str());
                ImGui::EndTooltip();
            }
        }
        ImGui::EndCombo();
    }
    help_marker(
        T("By default the codecs enabled in the Algorithms panel are used. Choosing one codec here uses only "
          "that codec, with its parameters from the Algorithms panel; blocks that do not shrink are still "
          "stored raw."));
    if (m.codec.empty()) {
        std::string on;
        for (const auto& [key, c] : m.codecs)
            if (c.enabled)
                on += (on.empty() ? "" : ", ") + key;
        ImGui::TextWrapped("%s: %s", T("Enabled"),
                           on.empty() ? T("none (data is stored uncompressed)") : on.c_str());
        if (ImGui::SmallButton(T("Algorithms...")))
            ui.focus_algorithms = true;
        ImGui::SameLine();
        if (ImGui::SmallButton(T("Transformations...")))
            ui.focus_transforms = true;
        return;
    }
    if (m.codec == "store")
        return;
    const auto* e = reg.find(m.codec);
    auto it = m.codecs.find(m.codec);
    if (!e || it == m.codecs.end())
        return;
    param_controls(e->info, it->second.params);
}

std::string operations_label(const MethodInfo& i) {
    std::string s;
    if (i.has_encoder)
        s = T("compress");
    if (i.has_decoder)
        s += std::string(s.empty() ? "" : ", ") + T("decompress");
    return s;
}

std::string status_label(const MethodInfo& i) {
    std::string s(tier_name(i.tier));
    if (i.tier == Tier::experimental)
        s += std::string(", ") + T("experimental");
    if (!i.stable_public_format)
        s += std::string(", ") + T("format not frozen");
    return s;
}

// Algorithm manager: every codec compiled into this build with
// its characteristics, enabled state, and parameters.
void algorithms_panel(Model& m, UiState& ui) {
    if (ui.focus_algorithms) {
        ImGui::SetNextWindowFocus();
        ui.focus_algorithms = false;
    }
    if (!ImGui::Begin(T("Algorithms"))) {
        ImGui::End();
        return;
    }
    const auto& reg = Registry::instance();
    const bool modified = m.codecs_modified();
    ImGui::Text("%s %s%s", T("Codec settings of profile"), m.profile_name().c_str(),
                modified ? T(" (modified)") : "");
    ImGui::SameLine();
    ImGui::BeginDisabled(!modified);
    if (ImGui::SmallButton(T("Revert to profile")))
        m.reset_codecs();
    ImGui::EndDisabled();
    if (!m.codec.empty())
        ImGui::TextColored(col_warning(), "%s '%s'; %s", T("The Create panel uses only"), m.codec.c_str(),
                           T("the enabled states below apply when it is set back to the enabled codecs."));

    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
    ImGui::InputTextWithHint("##codecsearch", T("Search name, family, license, use..."), ui.codec_filter,
                             sizeof(ui.codec_filter));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 11);
    if (ImGui::BeginCombo("##codecgroup", T(codec_group_name(ui.codec_group)))) {
        for (auto g : {CodecGroup::all, CodecGroup::core, CodecGroup::extended, CodecGroup::experimental,
                       CodecGroup::stable_format})
            if (ImGui::Selectable(T(codec_group_name(g)), g == ui.codec_group))
                ui.codec_group = g;
        ImGui::EndCombo();
    }
    const auto shown = codec_keys(ui.codec_filter, ui.codec_group);
    ImGui::SameLine();
    if (ImGui::Button(T("Enable shown")))
        m.set_codecs_enabled(shown, true);
    ImGui::SameLine();
    if (ImGui::Button(T("Disable shown")))
        m.set_codecs_enabled(shown, false);
    ImGui::SameLine();
    ImGui::TextDisabled("%zu / %zu", shown.size(), m.codecs.size());

    const ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollX |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_Hideable | ImGuiTableFlags_Reorderable;
    if (ImGui::BeginTable("codecs", 13, flags, ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 9))) {
        ImGui::TableSetupScrollFreeze(2, 1);
        ImGui::TableSetupColumn(T("On"), ImGuiTableColumnFlags_NoHide | ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn(T("Codec"), ImGuiTableColumnFlags_NoHide);
        ImGui::TableSetupColumn(T("Family"));
        ImGui::TableSetupColumn(T("Version"));
        ImGui::TableSetupColumn(T("Availability"));
        ImGui::TableSetupColumn(T("Operations"));
        ImGui::TableSetupColumn(T("Levels"));
        ImGui::TableSetupColumn(T("Speed"));
        ImGui::TableSetupColumn(T("Memory"));
        ImGui::TableSetupColumn(T("Suitable for"));
        ImGui::TableSetupColumn(T("Decoder requirements"));
        ImGui::TableSetupColumn(T("License"));
        ImGui::TableSetupColumn(T("Status"));
        ImGui::TableHeadersRow();
        auto cell = [](std::string_view text) {
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(text.data(), text.data() + text.size());
        };
        for (const auto& key : shown) {
            const auto* e = reg.find(key);
            auto it = m.codecs.find(key);
            if (!e || it == m.codecs.end())
                continue;
            const auto& i = e->info;
            const bool available = e->availability == Availability::available;
            ImGui::PushID(key.c_str());
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!available);
            bool on = it->second.enabled;
            if (ImGui::Checkbox("##on", &on))
                m.set_codecs_enabled({key}, on);
            ImGui::EndDisabled();
            ImGui::TableNextColumn();
            if (ImGui::Selectable(std::string(i.display_name).c_str(), ui.codec_selected == key,
                                  ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
                ui.codec_selected = key;
            cell(i.family);
            cell(std::string(i.library) + " " + std::string(i.library_version));
            cell(available ? std::string(T("available"))
                           : std::string(T("unavailable")) + ": " + std::string(e->unavailable_reason));
            cell(operations_label(i));
            cell(level_range(i));
            cell(i.speed_note);
            cell(i.memory_note);
            cell(i.suitable_for);
            cell(i.decoder_note);
            cell(i.license);
            cell(status_label(i));
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    const auto* sel = reg.find(ui.codec_selected);
    auto sit = m.codecs.find(ui.codec_selected);
    if (sel && sit != m.codecs.end()) {
        const auto& i = sel->info;
        ImGui::SeparatorText((std::string(i.display_name) + " - " + T("parameters")).c_str());
        ImGui::TextWrapped("%s", std::string(i.suitable_for).c_str());
        ImGui::TextDisabled("%s: %s  |  %s: %s", T("Speed"), std::string(i.speed_note).c_str(), T("Memory"),
                            std::string(i.memory_note).c_str());
        if (i.params.empty()) {
            ImGui::TextUnformatted(T("This codec has no adjustable parameters."));
        } else {
            param_controls(i, sit->second.params);
            if (ImGui::SmallButton(T("Library defaults")))
                sit->second.params = default_params(i);
            help_marker(
                T("Only parameters the linked library implements are offered. Parameters marked as stored "
                  "are recorded in the archive; the others affect only the compressor."));
        }
    } else {
        ImGui::TextDisabled("%s", T("Select a codec to see and change its parameters."));
    }
    ImGui::End();
}

// Transformation manager: block filters and stream transforms
// of the working profile, with applicability, constraints, and the reason a
// transformation cannot be enabled or would have no effect.
void transforms_panel(Model& m, UiState& ui) {
    if (ui.focus_transforms) {
        ImGui::SetNextWindowFocus();
        ui.focus_transforms = false;
    }
    if (!ImGui::Begin(T("Transformations"))) {
        ImGui::End();
        return;
    }
    const auto& reg = Registry::instance();
    const bool modified = m.transforms_modified();
    ImGui::Text("%s %s%s", T("Reversible transformations of profile"), m.profile_name().c_str(),
                modified ? T(" (modified)") : "");
    ImGui::SameLine();
    ImGui::BeginDisabled(!modified);
    if (ImGui::SmallButton(T("Revert to profile##transforms")))
        m.reset_transforms();
    ImGui::EndDisabled();
    help_marker(
        T("Block filters run before the codec the optimizer picks for each block (it samples at most three "
          "per block and keeps one only when it saves at least 1%). Stream transforms run before blocks are "
          "formed, on each file and again on the parts they produce, up to the nesting depth and expansion "
          "limits in Resources; for each stream the first recommended transformation whose inverse "
          "reproduces it is used. Format rules with 'store' or 'no_transforms' exclude files."));

    const ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollX |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_Hideable;
    if (ImGui::BeginTable("transforms", 8, flags, ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 12))) {
        ImGui::TableSetupScrollFreeze(2, 1);
        ImGui::TableSetupColumn(T("On"), ImGuiTableColumnFlags_NoHide | ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn(T("Transformation"), ImGuiTableColumnFlags_NoHide);
        ImGui::TableSetupColumn(T("Kind"));
        ImGui::TableSetupColumn(T("Applies to"));
        ImGui::TableSetupColumn(T("Constraints"));
        ImGui::TableSetupColumn(T("Status"));
        ImGui::TableSetupColumn(T("Library"));
        ImGui::TableSetupColumn(T("License"));
        ImGui::TableHeadersRow();
        auto cell = [](std::string_view text) {
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(text.data(), text.data() + text.size());
        };
        for (const auto& key : transform_keys()) {
            const auto* e = reg.find(key);
            auto it = m.transforms.find(key);
            if (!e || it == m.transforms.end())
                continue;
            const auto& i = e->info;
            const std::string blocker = m.transform_blocker(key);
            const std::string inactive = it->second ? m.transform_inactive(key) : std::string();
            ImGui::PushID(key.c_str());
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!blocker.empty() && !it->second);
            bool on = it->second;
            if (ImGui::Checkbox("##on", &on))
                m.set_transforms_enabled({key}, on);
            ImGui::EndDisabled();
            cell(std::string(i.display_name) + " (" + key + ")");
            cell(i.kind == MethodKind::filter ? T("block filter") : T("stream transform"));
            cell(i.suitable_for);
            std::string c;
            auto add = [&](std::string_view s) { c += (c.empty() ? "" : "; ") + std::string(s); };
            if (i.whole_buffer)
                add("whole stream in memory");
            if (i.pinned_encoder)
                add("pinned encoder implementation");
            add(i.stable_public_format ? "stable public format" : "not for preservation profiles");
            if (e->availability == Availability::available && !i.safe_for_untrusted)
                add("not for untrusted input");
            if (!i.memory_note.empty())
                add(i.memory_note);
            cell(c);
            if (!blocker.empty()) {
                ImGui::TableNextColumn();
                ImGui::TextColored(col_warning(), "%s", blocker.c_str());
            } else if (!inactive.empty()) {
                ImGui::TableNextColumn();
                ImGui::TextColored(col_warning(), "%s", inactive.c_str());
            } else {
                cell(it->second ? T("enabled") : T("disabled"));
            }
            cell(i.library.empty() ? std::string("native")
                                   : std::string(i.library) + " " + std::string(i.library_version));
            cell(i.license);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    if (ImGui::CollapsingHeader(T("Transformation coverage"))) {
        if (ImGui::BeginTable("coverage", 2,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupColumn(T("Requested transformation"));
            ImGui::TableSetupColumn(T("Implemented by"));
            ImGui::TableHeadersRow();
            for (const auto& cat : transform_categories()) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(T(cat.name));
                ImGui::TableNextColumn();
                std::string by;
                for (const auto k : cat.methods) {
                    const auto* e = reg.find(k);
                    if (e && e->availability == Availability::available)
                        by += (by.empty() ? "" : ", ") + std::string(k);
                }
                if (!by.empty() && *cat.note)
                    by += " - ";
                ImGui::TextWrapped("%s%s", by.c_str(), cat.note);
            }
            ImGui::EndTable();
        }
    }
    ImGui::End();
}

void pick_files_ui(Model& m, UiState& ui, Platform& platform, bool archive_only,
                   void (*use)(Model&, UiState&, const std::vector<std::filesystem::path>&)) {
    platform.open_files(
        [&m, &ui, use](const auto& p) {
            if (!p.empty())
                // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
                m.post([p, &ui, use](Model& mm) { use(mm, ui, p); });
        },
        archive_only);
}

void pick_folders_ui(Model& m, UiState& ui, Platform& platform,
                     void (*use)(Model&, UiState&, const std::vector<std::filesystem::path>&)) {
    platform.open_folders([&m, &ui, use](const auto& p) {
        if (!p.empty())
            // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
            m.post([p, &ui, use](Model& mm) { use(mm, ui, p); });
    });
}

// The main dashboard.
void dashboard_panel(Model& m, UiState& ui, Platform& platform) {
    if (ui.focus_dashboard) {
        ImGui::SetNextWindowFocus();
        ui.focus_dashboard = false;
    }
    if (!ImGui::Begin(T("Dashboard"))) {
        ImGui::End();
        return;
    }
    const Dashboard d = m.dashboard();
    const auto label_value = [](const char* label, const std::string& value) {
        ImGui::TextDisabled("%s:", label);
        ImGui::SameLine();
        ImGui::TextWrapped("%s", value.c_str());
    };
    ImGui::SeparatorText(T("Inputs"));
    if (ImGui::Button(T("Add files...")))
        pick_files_ui(m, ui, platform, false, [](Model& mm, UiState&, const auto& p) { mm.add_inputs(p); });
    ImGui::SameLine();
    if (ImGui::Button(T("Add folder...")))
        pick_folders_ui(m, ui, platform, [](Model& mm, UiState&, const auto& p) { mm.add_inputs(p); });
    ImGui::SameLine();
    if (ImGui::Button(T("Edit inputs")))
        ui.focus_create = true;
    if (d.inputs == 0) {
        ImGui::TextDisabled(
            "%s", T("No inputs. Add files or folders (from any drive), or drop them on the window."));
    } else {
        std::string names;
        for (std::size_t i = 0; i < m.inputs().size() && i < 3; ++i)
            names += (i ? ", " : "") + m.inputs()[i].display;
        if (d.inputs > 3)
            names += std::format(" {} {}", T("and"), std::format("{} {}", d.inputs - 3, T("more")));
        label_value(T("Selected"), names);
        if (!d.totals.ready)
            ImGui::TextDisabled("%s", T("Counting files..."));
        else {
            label_value(T("Original size"), format_bytes(d.totals.bytes));
            label_value(T("Files and folders"), std::format("{} {}, {} {}", d.totals.files, T("files"),
                                                            d.totals.directories, T("folders")));
            std::string types;
            if (!d.formats.empty())
                for (std::size_t i = 0; i < d.formats.size() && i < 8; ++i)
                    types += (i ? ", " : "") + d.formats[i].first + " " + format_bytes(d.formats[i].second);
            else
                for (std::size_t i = 0; i < d.totals.types.size() && i < 8; ++i)
                    types += (i ? ", " : "") + d.totals.types[i].first + " " +
                             format_bytes(d.totals.types[i].second);
            label_value(d.formats.empty() ? T("File types (by name)") : T("File types (detected)"),
                        types.empty() ? "-" : types);
        }
        if (d.estimated) {
            const auto pct = [&](std::uint64_t n) {
                return d.estimate_input
                           ? static_cast<double>(n) * 100.0 / static_cast<double>(d.estimate_input)
                           : 0.0;
            };
            label_value(T("Estimated compressibility"),
                        std::format("{} - {} ({:.1f}% - {:.1f}% {}), {} {}, {} {}",
                                    format_bytes(d.estimate_low), format_bytes(d.estimate_high),
                                    pct(d.estimate_low), pct(d.estimate_high), T("of the input"),
                                    T("expected"), format_bytes(d.estimate_expected), d.estimate_confidence,
                                    T("confidence")));
            if (d.estimate_stale)
                ImGui::TextColored(col_warning(), "%s",
                                   T("The inputs or settings changed since this estimate."));
        } else {
            label_value(T("Estimated compressibility"), T("not estimated yet"));
        }
        ImGui::BeginDisabled(m.status(JobKind::analyze).kind != JobKind::none);
        if (ImGui::SmallButton(T("Estimate")))
            m.start_analyze();
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextDisabled("%s", T("(samples the inputs; details in the Strategy planner)"));
    }

    ImGui::SeparatorText(T("Settings"));
    label_value(T("Profile"), d.objective.empty()
                                  ? d.profile
                                  : std::format("{} ({} {})", d.profile, T("objective"), d.objective));
    if (!d.profile_problem.empty())
        ImGui::TextColored(col_error(), "%s", d.profile_problem.c_str());
    if (!d.budgets.empty() &&
        ImGui::BeginTable("budgets", 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
        for (const auto& [label, value] : d.budgets) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", T(label.c_str()));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(value.c_str());
        }
        ImGui::EndTable();
    }
    label_value(T("Archive output"),
                d.output.empty() ? std::string(T("not chosen")) : utf8_from_path(d.output));

    ImGui::SeparatorText(T("Processing"));
    std::string state = d.running ? std::format("{} {}", d.running, T("running")) : std::string(T("idle"));
    if (d.queued)
        state += std::format(", {} {}", d.queued, T("queued"));
    if (m.queue_paused())
        state += std::string(", ") + T("queue paused");
    label_value(T("Status"), state);
    if (d.running) {
        const JobStatus& s = d.status;
        const std::string overlay =
            d.overall >= 0 ? std::format("{:.1f}%", d.overall * 100.0) : std::string("...");
        ImGui::ProgressBar(d.overall >= 0 ? static_cast<float>(d.overall)
                                          : -1.0f * static_cast<float>(ImGui::GetTime()),
                           ImVec2(-1, 0), overlay.c_str());
        label_value(T("Current job"),
                    std::format("{} ({})", job_kind_name(s.kind), engine::job_phase_name(s.phase)));
        label_value(T("Remaining"),
                    s.eta_seconds ? format_duration(*s.eta_seconds) : std::string(T("not known yet")));
        label_value(T("Throughput"), format_bytes(static_cast<std::uint64_t>(s.throughput)) + "/s");
    }
    if (d.have_sizes) {
        const char* when = d.live ? T("so far") : T("last creation");
        label_value(T("Compressed output"), std::format("{} ({} {}, {})", format_bytes(d.output_bytes),
                                                        T("from"), format_bytes(d.input_bytes), when));
        label_value(T("Compression ratio"),
                    std::format("{:.2f}% {}", d.ratio * 100.0, T("of the original size")));
        label_value(T("Net savings"),
                    d.savings >= 0
                        ? format_bytes(static_cast<std::uint64_t>(d.savings))
                        : std::format("{} ({})", format_bytes(static_cast<std::uint64_t>(-d.savings)),
                                      T("larger than the input")));
    } else {
        label_value(T("Compressed output"), T("no archive created yet"));
    }
    label_value(T("Memory"), d.engine_bytes
                                 ? std::format("{} ({} {})", format_bytes(d.resident_bytes),
                                               format_bytes(d.engine_bytes), T("in engine buffers"))
                                 : format_bytes(d.resident_bytes));
    label_value(T("CPU"), std::format("{:.0f}% {}", d.cpu_percent, T("of all logical processors")));
    ImGui::End();
}

// Completion and failure notices in the bottom-right corner; a click shows
// the job in the Jobs panel.
void toasts(UiState& ui) {
    const double now = ImGui::GetTime();
    std::erase_if(ui.toasts, [now](const UiState::Toast& t) { return t.until <= now; });
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float pad = ImGui::GetFontSize();
    float y = vp->WorkPos.y + vp->WorkSize.y - pad;
    for (std::size_t i = ui.toasts.size(); i-- > 0;) {
        auto& t = ui.toasts[i];
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - pad, y), ImGuiCond_Always,
                                ImVec2(1, 1));
        ImGui::SetNextWindowBgAlpha(0.95f);
        const std::string id = std::format("##toast{}", t.notice.job);
        ImGui::Begin(id.c_str(), nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                         ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking);
        ImGui::PushTextWrapPos(pad * 26);
        const bool ok = t.notice.state == JobState::done;
        ImGui::TextColored(ok ? col_success() : col_error(), "%s",
                           std::format("{} {} ({})", job_kind_name(t.notice.kind),
                                       ok ? T("finished") : T("failed"), format_duration(t.notice.seconds))
                               .c_str());
        ImGui::TextWrapped("%s", t.notice.title.c_str());
        if (!t.notice.summary.empty())
            ImGui::TextWrapped("%s", t.notice.summary.c_str());
        ImGui::TextDisabled("%s", T("Click to show it in the Jobs panel"));
        ImGui::PopTextWrapPos();
        if (ImGui::IsWindowHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            ui.job_selected = t.notice.job;
            ui.focus_jobs = true;
            t.until = 0;
        }
        y -= ImGui::GetWindowHeight() + pad * 0.5f;
        ImGui::End();
    }
}

void trigger_create(Model& m, UiState& ui) {
    const auto ready = m.create_readiness();
    if (!ready.ready())
        return;
    if (ready.output_exists) {
        ui.focus_create = true;
        ui.confirm_overwrite_archive = true;
    } else {
        m.start_create(false);
    }
}

void trigger_extract_all(Model& m, UiState& ui) {
    if (!m.summary() || m.extract_options.destination.empty())
        return;
    const auto& o = m.extract_options;
    if (o.existing == engine::ExistingPolicy::overwrite && !o.dry_run) {
        ui.focus_archive = true;
        ui.confirm_overwrite_extract = true;
        ui.confirm_overwrite_extract_selected = false;
    } else if (m.start_extract(false)) {
        ui.extract_reveal = m.extract_generation() + 1;
    }
}

void create_panel(Model& m, UiState& ui, Platform& platform) {
    if (ui.focus_create) {
        ImGui::SetNextWindowFocus();
        ui.focus_create = false;
    }
    if (!ImGui::Begin(T("Create archive"))) {
        ImGui::End();
        return;
    }
    ImGui::SeparatorText(T("Inputs"));
    if (ImGui::Button(T("Add files...")))
        // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
        platform.open_files([&m](const auto& p) { m.post([p](Model& mm) { mm.add_inputs(p); }); }, false);
    ImGui::SameLine();
    if (ImGui::Button(T("Add folder...")))
        // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
        platform.open_folders([&m](const auto& p) { m.post([p](Model& mm) { mm.add_inputs(p); }); });
    ImGui::SameLine();
    if (ImGui::Button(T("Clear")))
        m.clear_inputs();
    ImGui::SameLine();
    ImGui::TextDisabled("%s", T("(or drop files and folders on the window)"));
    if (ImGui::BeginTable("inputs", 3,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                          ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 6))) {
        ImGui::TableSetupColumn(T("Path"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(T("Type"), ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableHeadersRow();
        std::optional<std::size_t> remove;
        for (std::size_t i = 0; i < m.inputs().size(); ++i) {
            const auto& in = m.inputs()[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(in.display.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(in.directory ? T("folder") : T("file"));
            ImGui::TableNextColumn();
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::SmallButton(T("Remove")))
                remove = i;
            ImGui::PopID();
        }
        ImGui::EndTable();
        if (remove)
            m.remove_input(*remove);
    }
    const auto& t = m.totals();
    if (!m.inputs().empty()) {
        if (!t.ready)
            ImGui::TextDisabled("%s", T("Counting files..."));
        else {
            ImGui::Text("%s: %s   %s: %llu   %s: %llu   %s: %llu", T("Total size"),
                        format_bytes(t.bytes).c_str(), T("Files"), static_cast<unsigned long long>(t.files),
                        T("Folders"), static_cast<unsigned long long>(t.directories), T("Links"),
                        static_cast<unsigned long long>(t.links));
            if (!t.types.empty()) {
                std::string types;
                for (std::size_t i = 0; i < t.types.size() && i < 8; ++i)
                    types += (i ? ", " : "") + t.types[i].first + " " + format_bytes(t.types[i].second);
                ImGui::TextWrapped("%s: %s", T("File types"), types.c_str());
            }
            if (t.issues)
                ImGui::TextColored(col_warning(), "%s: %llu", T("Unreadable items"),
                                   static_cast<unsigned long long>(t.issues));
        }
    }

    ImGui::SeparatorText(T("Settings"));
    if (ImGui::BeginCombo(T("Profile"), m.profile_name().c_str())) {
        for (const auto& p : m.profiles()) {
            if (ImGui::Selectable(p.name.c_str(), p.name == m.profile_name()))
                m.select_profile(p.name);
            if (ImGui::BeginItemTooltip()) {
                ImGui::TextUnformatted(p.description.c_str());
                ImGui::EndTooltip();
            }
        }
        ImGui::EndCombo();
    }
    codec_controls(m, ui);
    int threads = static_cast<int>(m.threads);
    if (ImGui::SliderInt(T("Threads"), &threads, 0,
                         static_cast<int>(std::max(1u, std::thread::hardware_concurrency())),
                         threads == 0 ? T("automatic") : "%d", ImGuiSliderFlags_AlwaysClamp))
        m.threads = static_cast<unsigned>(threads);
    ImGui::Checkbox(T("Verify the archive after writing"), &m.post_write_verify);
    help_marker(T(
        "Every block is always verified before it is written. This re-reads the finished archive and checks "
        "every file digest."));
    ImGui::Checkbox(T("Deterministic output"), &m.deterministic);
    help_marker(T("Identical inputs and settings produce a byte-identical archive."));
    ImGui::Checkbox(T("Encrypt"), &m.encrypt);
    help_marker(
        T("Contents, names, and metadata are sealed with XChaCha20-Poly1305 under a key derived from the "
          "password with Argon2id. The archive cannot be opened without the password, and a lost password "
          "cannot be recovered."));
    if (m.encrypt) {
        ImGui::InputText(T("Password"), m.password.data(), m.password.capacity(),
                         ImGuiInputTextFlags_Password);
        ImGui::InputText(T("Repeat password"), m.password_again.data(), m.password_again.capacity(),
                         ImGuiInputTextFlags_Password);
    }
    const int most = static_cast<int>(archive::kMaxRecoveryPercent);
    int recovery = static_cast<int>(m.recovery_percent);
    if (ImGui::SliderInt(T("Recovery record"), &recovery, 0, most, recovery == 0 ? T("none") : "%d%%",
                         ImGuiSliderFlags_AlwaysClamp))
        m.recovery_percent = static_cast<unsigned>(recovery);
    help_marker(
        T("Adds this much parity to the archive. While no more than that is damaged, and a third of the "
          "record's own checksums is left, File > Repair archive... restores the whole archive."));
    path_input(T("Output archive"), m.output);
    ImGui::SameLine();
    if (ImGui::Button(T("Browse...##out")))
        platform.save_archive(
            [&m](const auto& p) {
                if (!p.empty())
                    // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
                    m.post([p](Model& mm) { mm.output = p.front(); });
            },
            m.output);

    const auto ready = m.create_readiness();
    for (const auto& p : ready.problems)
        ImGui::TextColored(col_error(), "- %s", p.c_str());
    ImGui::BeginDisabled(!ready.ready());
    const std::string create_label =
        std::string(m.busy() ? T("Queue archive") : T("Create archive")) + "##create";
    if (ImGui::Button(create_label.c_str(), ImVec2(ImGui::GetFontSize() * 12, 0)))
        trigger_create(m, ui);
    ImGui::EndDisabled();
    progress_panel(m, JobKind::create);

    if (const auto& r = m.last_create()) {
        ImGui::SeparatorText(T("Last result"));
        const double ratio =
            r->input_bytes ? static_cast<double>(r->archive_bytes) / static_cast<double>(r->input_bytes) : 0;
        ImGui::Text(
            "%s -> %s  (%.2f%%, %s %s)", format_bytes(r->input_bytes).c_str(),
            format_bytes(r->archive_bytes).c_str(), ratio * 100.0, T("saved"),
            format_bytes(r->input_bytes > r->archive_bytes ? r->input_bytes - r->archive_bytes : 0).c_str());
        ImGui::Text("%llu %s, %llu %s, %llu %s, %.2f s", static_cast<unsigned long long>(r->files),
                    T("files"), static_cast<unsigned long long>(r->directories), T("folders"),
                    static_cast<unsigned long long>(r->blocks), T("blocks"), r->seconds);
        if (r->reencoded_files)
            ImGui::TextWrapped("%llu %s", static_cast<unsigned long long>(r->reencoded_files),
                               T("files stored as content-identical re-encodings (fidelity content)"));
        for (const auto& meth : r->methods)
            ImGui::BulletText("%s", meth.c_str());
        excluded_list(r->excluded, T("Excluded by rules"));
        if (!r->dedup.strategy.empty())
            ImGui::TextWrapped("%s (%s): %llu %s (%s), %llu %s (%s)", T("Deduplication"),
                               r->dedup.strategy.c_str(),
                               static_cast<unsigned long long>(r->dedup.duplicate_chunks),
                               T("repeated chunks"), format_bytes(r->dedup.duplicate_chunk_bytes).c_str(),
                               static_cast<unsigned long long>(r->dedup.shared_streams), T("shared streams"),
                               format_bytes(r->dedup.shared_stream_bytes).c_str());
        if (r->dictionaries.trained) {
            ImGui::TextWrapped("%s: %llu %s, %llu %s (%s), %llu %s", T("Dictionaries"),
                               static_cast<unsigned long long>(r->dictionaries.trained), T("trained"),
                               static_cast<unsigned long long>(r->dictionaries.stored), T("stored"),
                               format_bytes(r->dictionaries.stored_bytes).c_str(),
                               static_cast<unsigned long long>(r->dictionaries.blocks_using),
                               T("blocks read one"));
            if (!r->dictionaries.notes.empty() && ImGui::TreeNode(T("Dictionary decisions"))) {
                for (const auto& n : r->dictionaries.notes)
                    ImGui::BulletText("%s", n.c_str());
                ImGui::TreePop();
            }
        }
        if (!r->deltas.notes.empty()) {
            ImGui::TextWrapped("%s: %llu %s, %llu %s (%s), %llu %s", T("Delta coding"),
                               static_cast<unsigned long long>(r->deltas.similar), T("similar streams"),
                               static_cast<unsigned long long>(r->deltas.stored), T("delta-coded"),
                               format_bytes(r->deltas.stored_bytes).c_str(),
                               static_cast<unsigned long long>(r->deltas.blocks_using), T("read their base"));
            if (ImGui::TreeNode(T("Delta decisions"))) {
                for (const auto& n : r->deltas.notes)
                    ImGui::BulletText("%s", n.c_str());
                ImGui::TreePop();
            }
        }
        ImGui::Text("%s: %s", T("Post-write verification"),
                    r->post_write_verified ? T("passed") : T("not run"));
        if (!r->issues.empty() && ImGui::TreeNode(T("Skipped items"))) {
            for (const auto& i : r->issues)
                ImGui::BulletText("%s: %s", i.path.c_str(), i.message.c_str());
            ImGui::TreePop();
        }
        if (!r->transforms.empty()) {
            std::size_t applied = 0;
            for (const auto& rec : r->transforms)
                applied += rec.applied ? 1 : 0;
            const std::string label =
                std::format("{} ({} {}, {} {})###transform-records", T("Transformations"), applied,
                            T("applied"), r->transforms.size() - applied, T("not applied"));
            if (ImGui::TreeNode(label.c_str())) {
                // Parts are listed under the transform that produced them.
                for (const auto& rec : r->transforms) {
                    const float indent = static_cast<float>(rec.depth - 1) * ImGui::GetStyle().IndentSpacing;
                    if (indent > 0)
                        ImGui::Indent(indent);
                    ImGui::BulletText("%s%s%s %s: %s", rec.item.c_str(), rec.part.empty() ? "" : " / ",
                                      rec.part.c_str(), rec.method.c_str(), rec.note.c_str());
                    if (indent > 0)
                        ImGui::Unindent(indent);
                }
                ImGui::TreePop();
            }
        }
    }
    ImGui::End();
}

bool contains_nocase(std::string_view text, std::string_view query) {
    if (query.empty())
        return true;
    const auto lower = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
    return std::search(text.begin(), text.end(), query.begin(), query.end(),
                       [&](char a, char b) { return lower(a) == lower(b); }) != text.end();
}

// ---- Archive explorer: the folder tree, the listing of a
// folder (or of every entry matching the filter), and one entry's details.
ImVec4 problem_color() noexcept {
    return col_error();
}

void explorer_sync(const Model& m, UiState& ui) {
    if (ui.explorer_generation == m.archive_generation() && ui.explorer_open.size() == m.entries().size())
        return;
    ui.explorer_generation = m.archive_generation();
    ui.explorer_dir = 0;
    ui.explorer_open.assign(m.entries().size(), false);
    ui.explorer_entry.reset();
    ui.explorer_details.reset();
    ui.explorer_problems_only = false;
}

// Lists `dir` and expands the tree down to it.
void explorer_go(const Model& m, UiState& ui, std::uint64_t dir) {
    ui.explorer_dir = dir;
    for (auto p = dir; p != 0; p = m.entries()[static_cast<std::size_t>(p - 1)].parent)
        ui.explorer_open[static_cast<std::size_t>(p - 1)] = true;
}

void explorer_select(const Model& m, UiState& ui, std::size_t i) {
    if (ui.explorer_entry == i)
        return;
    ui.explorer_entry = i;
    ui.explorer_details = m.entry_details(i);
}

std::size_t leading_directories(const Model& m, const std::vector<std::size_t>& c) {
    std::size_t n = 0;
    while (n < c.size() && m.entries()[c[n]].type == archive::EntryType::directory)
        ++n;
    return n;
}

void explorer_tree(const Model& m, UiState& ui) {
    // Visible folders, depth first; only expanded folders are walked.
    struct Row {
        std::uint64_t dir;
        int depth;
    };
    std::vector<Row> rows{{0, 0}}, stack;
    auto push = [&](std::uint64_t dir, int depth) {
        const auto& c = m.children(dir);
        for (std::size_t k = leading_directories(m, c); k-- > 0;)
            stack.push_back({c[k] + 1, depth});
    };
    push(0, 1);
    while (!stack.empty()) {
        const Row r = stack.back();
        stack.pop_back();
        rows.push_back(r);
        if (ui.explorer_open[static_cast<std::size_t>(r.dir - 1)])
            push(r.dir, r.depth + 1);
    }
    const std::string root = utf8_from_path(m.archive_path().filename());
    ImGuiListClipper clip;
    clip.Begin(static_cast<int>(rows.size()));
    while (clip.Step())
        for (int k = clip.DisplayStart; k < clip.DisplayEnd; ++k) {
            const Row& r = rows[static_cast<std::size_t>(k)];
            const EntryRow* e = r.dir ? &m.entries()[static_cast<std::size_t>(r.dir - 1)] : nullptr;
            ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick |
                                       ImGuiTreeNodeFlags_SpanAvailWidth |
                                       ImGuiTreeNodeFlags_NoTreePushOnOpen;
            if (ui.explorer_dir == r.dir)
                flags |= ImGuiTreeNodeFlags_Selected;
            if (!e || leading_directories(m, m.children(r.dir)) == 0)
                flags |= ImGuiTreeNodeFlags_Leaf;
            const bool open = e && ui.explorer_open[static_cast<std::size_t>(r.dir - 1)];
            if (r.depth > 0)
                ImGui::Indent(static_cast<float>(r.depth) * ImGui::GetStyle().IndentSpacing);
            const bool problems = e ? e->problems > 0 : m.problem_entries() > 0;
            if (problems)
                ImGui::PushStyleColor(ImGuiCol_Text, problem_color());
            ImGui::SetNextItemOpen(open, ImGuiCond_Always);
            ImGui::PushID(static_cast<int>(r.dir));
            const bool now = ImGui::TreeNodeEx("dir", flags, "%s", e ? e->name.c_str() : root.c_str());
            ImGui::PopID();
            if (problems)
                ImGui::PopStyleColor();
            if (e && now != open)
                ui.explorer_open[static_cast<std::size_t>(r.dir - 1)] = now;
            if ((ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) ||
                (ImGui::IsItemFocused() &&
                 (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter) ||
                  ImGui::IsKeyPressed(ImGuiKey_Space))))
                ui.explorer_dir = r.dir;
            if (problems && ImGui::IsItemHovered())
                ImGui::SetTooltip("%llu %s",
                                  static_cast<unsigned long long>(e ? e->problems : m.problem_entries()),
                                  T("entries with problems"));
            if (r.depth > 0)
                ImGui::Unindent(static_cast<float>(r.depth) * ImGui::GetStyle().IndentSpacing);
        }
}

void explorer_listing(Model& m, UiState& ui) {
    const auto& es = m.entries();
    const std::string_view filter(ui.entry_filter);
    const bool flat = !filter.empty() || ui.explorer_problems_only;
    std::vector<std::size_t> found;
    if (flat)
        for (std::size_t i = 0; i < es.size(); ++i)
            if (contains_nocase(es[i].path, filter) && (!ui.explorer_problems_only || !es[i].problem.empty()))
                found.push_back(i);
    const auto& list = flat ? found : m.children(ui.explorer_dir);
    if (flat) {
        ImGui::TextDisabled("%zu %s", found.size(), T("matching entries"));
    } else {
        // Breadcrumb: the archive, then each folder down to the one listed.
        std::vector<std::uint64_t> chain;
        for (auto p = ui.explorer_dir; p != 0; p = es[static_cast<std::size_t>(p - 1)].parent)
            chain.push_back(p);
        ImGui::PushID("crumbs");
        if (ImGui::SmallButton(utf8_from_path(m.archive_path().filename()).c_str()))
            ui.explorer_dir = 0;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            ImGui::SameLine();
            ImGui::TextDisabled("/");
            ImGui::SameLine();
            ImGui::PushID(static_cast<int>(*it));
            if (ImGui::SmallButton(es[static_cast<std::size_t>(*it - 1)].name.c_str()))
                ui.explorer_dir = *it;
            ImGui::PopID();
        }
        ImGui::PopID();
    }
    if (!ImGui::BeginTable("listing", 6,
                           ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                               ImGuiTableFlags_Resizable,
                           ImVec2(0, 0)))
        return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn(flat ? T("Path") : T("Name"), ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn(T("Type"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Size"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Stored"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Codec"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Modified"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableHeadersRow();
    // Virtualized: only visible rows are submitted (millions of entries stay responsive).
    ImGuiListClipper clip;
    clip.Begin(static_cast<int>(list.size()));
    std::size_t reveal = list.size();
    if (ui.explorer_reveal && ui.explorer_entry)
        if (const auto it = std::find(list.begin(), list.end(), *ui.explorer_entry); it != list.end()) {
            reveal = static_cast<std::size_t>(it - list.begin());
            clip.IncludeItemByIndex(static_cast<int>(reveal));
        }
    std::optional<std::uint64_t> go;
    while (clip.Step())
        for (int row = clip.DisplayStart; row < clip.DisplayEnd; ++row) {
            const std::size_t i = list[static_cast<std::size_t>(row)];
            const auto& e = es[i];
            const bool dir = e.type == archive::EntryType::directory;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (static_cast<std::size_t>(row) == reveal)
                ImGui::SetScrollHereY(0.5f);
            ImGui::PushID(static_cast<int>(i));
            bool sel = m.selected[i];
            if (ImGui::Checkbox("##sel", &sel))
                m.selected[i] = sel;
            ImGui::SameLine();
            const float x = ImGui::GetCursorPosX();
            const bool activated =
                ImGui::Selectable("##row", ui.explorer_entry == i,
                                  ImGuiSelectableFlags_AllowDoubleClick | ImGuiSelectableFlags_AllowOverlap);
            const bool key_enter = ImGui::IsItemFocused() && (ImGui::IsKeyPressed(ImGuiKey_Enter) ||
                                                              ImGui::IsKeyPressed(ImGuiKey_KeypadEnter));
            if (activated || key_enter) {
                explorer_select(m, ui, i);
                if (dir && (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) || key_enter))
                    go = i + 1;
            }
            if (e.problems && ImGui::IsItemHovered())
                ImGui::SetTooltip("%s",
                                  e.problem.empty()
                                      ? std::format("{} {}", e.problems, T("entries with problems")).c_str()
                                      : e.problem.c_str());
            ImGui::SameLine(x);
            if (e.problems)
                ImGui::PushStyleColor(ImGuiCol_Text, problem_color());
            ImGui::TextUnformatted(flat ? e.path.c_str() : (dir ? e.name + "/" : e.name).c_str());
            if (e.problems)
                ImGui::PopStyleColor();
            ImGui::PopID();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(type_label(e.type));
            const bool content = dir || e.type == archive::EntryType::file;
            ImGui::TableNextColumn();
            if (content)
                ImGui::TextUnformatted(format_bytes(e.size).c_str());
            ImGui::TableNextColumn();
            if (content)
                ImGui::TextUnformatted(format_bytes(e.stored).c_str());
            ImGui::TableNextColumn();
            if (!dir)
                ImGui::TextUnformatted(e.codecs.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(time_label(e.mtime_ns).c_str());
        }
    ImGui::EndTable();
    if (go)
        explorer_go(m, ui, *go);
}

void name_list(const char* label, const std::vector<std::string>& names, std::uint64_t count) {
    if (count == 0)
        return;
    const std::string head = std::format("{} ({})###{}", label, count, label);
    if (!ImGui::TreeNode(head.c_str()))
        return;
    for (const auto& n : names)
        ImGui::BulletText("%s", n.c_str());
    if (count > names.size())
        ImGui::TextDisabled("%s", std::format("{} {}", count - names.size(), T("more")).c_str());
    ImGui::TreePop();
}

void explorer_details(Model& m, UiState& ui) {
    if (!ui.explorer_entry || !ui.explorer_details) {
        ImGui::TextDisabled("%s", T("Select an entry to see where and how its content is stored."));
        return;
    }
    const std::size_t i = *ui.explorer_entry;
    const auto& e = m.entries()[i];
    const auto& d = *ui.explorer_details;
    const bool dir = d.type == archive::EntryType::directory;
    ImGui::TextUnformatted(d.path.c_str());
    if (!e.problem.empty())
        ImGui::TextColored(problem_color(), "%s: %s", T("Damaged"), e.problem.c_str());
    else if (e.problems)
        ImGui::TextColored(problem_color(), "%llu %s", static_cast<unsigned long long>(e.problems),
                           T("entries below it have problems"));
    if (dir) {
        ImGui::Text("%s   %s: %llu   %s: %s   %s: %s", type_label(d.type), T("Entries below"),
                    static_cast<unsigned long long>(e.below), T("Content"), format_bytes(e.size).c_str(),
                    T("Archive bytes attributed"), format_bytes(e.stored).c_str());
    } else {
        ImGui::Text("%s   %s: %s   %s: %s", type_label(d.type), T("Size"), format_bytes(d.size).c_str(),
                    T("Archive bytes attributed"), format_bytes(d.attributed).c_str());
        if (d.size) {
            ImGui::SameLine();
            ImGui::TextDisabled("(%.1f%%)",
                                100.0 * static_cast<double>(d.attributed) / static_cast<double>(d.size));
        }
        help_marker(
            T("A block's archive bytes are divided among its chunks by length, and a chunk's share equally "
              "among the references to it. Shared dictionaries are not attributed to any entry."));
    }
    if (!d.digest.empty()) {
        ImGui::Text("BLAKE3-256: %s", d.digest.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton(T("Copy##digest")))
            ImGui::SetClipboardText(d.digest.c_str());
    }
    if (!d.streams.empty() &&
        ImGui::TreeNodeEx(T("Streams and transforms"), ImGuiTreeNodeFlags_DefaultOpen)) {
        for (const auto& n : d.streams) {
            const float indent = static_cast<float>(n.level) * ImGui::GetStyle().IndentSpacing;
            if (indent > 0)
                ImGui::Indent(indent);
            ImGui::BulletText("%s%s%s  %s", n.part.c_str(), n.part.empty() ? "" : ": ", n.method.c_str(),
                              format_bytes(n.size).c_str());
            if (indent > 0)
                ImGui::Unindent(indent);
        }
        if (d.streams_truncated)
            ImGui::TextDisabled("%s", T("Listing stopped: too many streams."));
        if (!d.transforms.empty()) {
            std::string all;
            for (const auto& t : d.transforms)
                all += (all.empty() ? "" : ", ") + t;
            ImGui::TextWrapped("%s: %s", T("Applied transformations"), all.c_str());
        }
        ImGui::TreePop();
    }
    if (!d.blocks.empty()) {
        const std::string head = std::format("{} ({})###blocks", T("Blocks"), d.blocks.size());
        if (ImGui::TreeNodeEx(head.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
            if (ImGui::BeginTable("blocks", 6,
                                  ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_Resizable)) {
                ImGui::TableSetupColumn(T("Block"), ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableSetupColumn(T("Method"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(T("Raw"), ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableSetupColumn(T("Stored"), ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableSetupColumn(T("Entry bytes"), ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableSetupColumn(T("Attributed"), ImGuiTableColumnFlags_WidthFixed);
                ImGui::TableHeadersRow();
                for (const auto& b : d.blocks) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%llu", static_cast<unsigned long long>(b.block));
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(b.method.c_str());
                    if (!b.reads.empty()) {
                        std::string s;
                        for (const auto r : b.reads)
                            s += std::format("{}{}", s.empty() ? "" : ", ", r);
                        ImGui::SameLine();
                        ImGui::TextDisabled("(%s %s)", T("reads stream"), s.c_str());
                    }
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(format_bytes(b.raw_size).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(format_bytes(b.stored_size).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(format_bytes(b.bytes).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(format_bytes(b.attributed).c_str());
                }
                ImGui::EndTable();
            }
            ImGui::TreePop();
        }
    }
    if (d.chunk_refs) {
        ImGui::Text("%s: %llu   %s: %llu (%s)", T("Chunk references"),
                    static_cast<unsigned long long>(d.chunk_refs), T("shared"),
                    static_cast<unsigned long long>(d.shared_refs), format_bytes(d.shared_bytes).c_str());
        name_list(T("Same content as"), d.same_content, d.same_content_count);
        name_list(T("Shares chunks with"), d.shares_chunks_with, d.shares_chunks_count);
    }
    if (!d.metadata.empty() && ImGui::TreeNodeEx(T("Metadata"), ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::BeginTable("metadata", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn(T("Field"), ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn(T("Value"), ImGuiTableColumnFlags_WidthStretch);
            for (const auto& [k, v] : d.metadata) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(k.c_str());
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", v.c_str());
            }
            ImGui::EndTable();
        }
        ImGui::TreePop();
    }
    if (ImGui::Button(T("Select for extraction")))
        m.selected[i] = true;
    ImGui::SameLine();
    if (ImGui::Button(T("Copy details")))
        ImGui::SetClipboardText(engine::entry_details_to_text(d).c_str());
}

// Asks for an archive and hands it to `use`.
void pick_archive(Model& m, Platform& platform, void (*use)(Model&, const std::filesystem::path&)) {
    platform.open_files(
        [&m, use](const auto& p) {
            if (!p.empty())
                // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
                m.post([p, use](Model& mm) { use(mm, p.front()); });
        },
        true);
}

void archive_panel(Model& m, UiState& ui, Platform& platform) {
    if (ui.focus_archive) {
        ImGui::SetNextWindowFocus();
        ui.focus_archive = false;
    }
    if (!ImGui::Begin(T("Archive"))) {
        ImGui::End();
        return;
    }
    if (ImGui::Button(T("Open archive...")))
        pick_archive(m, platform, [](Model& mm, const auto& p) { mm.open_archive(p); });
    const auto& s = m.summary();
    if (!s) {
        ImGui::TextDisabled("%s",
                            T("Open an archive, drop one on the window, or pass it on the command line."));
        progress_panel(m, JobKind::open_archive);
        ImGui::End();
        return;
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(s->path.c_str());

    ImGui::SeparatorText(T("Compatibility"));
    ImGui::Text("%s %u.%u   %s: %s", T("Format"), s->format_major, s->format_minor, T("Writer"),
                s->writer.c_str());
    ImGui::Text("%s: %s", T("Can be decoded by this build"), s->decodable ? T("yes") : T("NO"));
    ImGui::Text("%s: %s   %s: %s", T("Content"), format_bytes(s->content_bytes).c_str(), T("Archive"),
                format_bytes(s->archive_size).c_str());
    ImGui::Text("%s: %s", T("Largest block decode memory"), format_bytes(s->max_block_decode_memory).c_str());
    if (s->duplicate_chunk_refs || s->shared_stream_refs)
        ImGui::Text("%s: %llu %s (%s), %llu %s (%s)", T("Deduplicated"),
                    static_cast<unsigned long long>(s->duplicate_chunk_refs), T("repeated chunk references"),
                    format_bytes(s->duplicate_chunk_bytes).c_str(),
                    static_cast<unsigned long long>(s->shared_stream_refs), T("shared stream references"),
                    format_bytes(s->shared_stream_bytes).c_str());
    if (s->dependent_blocks)
        ImGui::Text("%s: %llu %s (%s), %llu %s", T("Dependencies"),
                    static_cast<unsigned long long>(s->dependency_streams), T("streams"),
                    format_bytes(s->dependency_bytes).c_str(),
                    static_cast<unsigned long long>(s->dependent_blocks), T("blocks read them"));
    if (ImGui::TreeNode(T("Required methods"))) {
        for (const auto& mu : s->methods)
            ImGui::BulletText("%s v%u  %s", mu.key.c_str(), mu.version,
                              mu.available ? "" : T("(not available)"));
        ImGui::TreePop();
    }
    if (!s->decompositions.empty()) {
        const std::string label =
            std::format("{} ({} {}, {} {})###decompositions", T("Decomposed files"), s->decompositions.size(),
                        T("files"), s->max_nesting, T("levels at most"));
        if (ImGui::TreeNode(label.c_str())) {
            constexpr std::size_t kShown = 2000;
            for (std::size_t i = 0; i < std::min(kShown, s->decompositions.size()); ++i) {
                const auto& f = s->decompositions[i];
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::TreeNode(f.path.c_str())) {
                    for (const auto& n : f.nodes) {
                        const float indent = static_cast<float>(n.level) * ImGui::GetStyle().IndentSpacing;
                        if (indent > 0)
                            ImGui::Indent(indent);
                        ImGui::BulletText("%s%s%s  %s", n.part.c_str(), n.part.empty() ? "" : ": ",
                                          n.method.c_str(), format_bytes(n.size).c_str());
                        if (indent > 0)
                            ImGui::Unindent(indent);
                    }
                    if (f.truncated)
                        ImGui::TextDisabled("%s", T("Listing stopped: too many streams."));
                    ImGui::TreePop();
                }
                ImGui::PopID();
            }
            if (s->decompositions.size() > kShown)
                ImGui::TextDisabled("%s", std::format("{} {} {}; packer inspect --tree {}", kShown, T("of"),
                                                      s->decompositions.size(), T("lists all"))
                                              .c_str());
            ImGui::TreePop();
        }
    }

    ImGui::SeparatorText(T("Entries"));
    explorer_sync(m, ui);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
    ImGui::InputTextWithHint("##filter", T("filter all entries"), ui.entry_filter, sizeof(ui.entry_filter));
    ImGui::SameLine();
    if (ImGui::SmallButton(T("Select all")))
        std::fill(m.selected.begin(), m.selected.end(), true);
    ImGui::SameLine();
    if (ImGui::SmallButton(T("Select none")))
        std::fill(m.selected.begin(), m.selected.end(), false);
    if (m.problem_entries()) {
        ImGui::SameLine();
        const std::string label =
            std::format("{} ({})###problems_only", T("Only entries with problems"), m.problem_entries());
        ImGui::PushStyleColor(ImGuiCol_Text, problem_color());
        ImGui::Checkbox(label.c_str(), &ui.explorer_problems_only);
        ImGui::PopStyleColor();
    }
    if (const auto u = m.unattributed_bytes()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s: %s", T("Shared dictionaries"), format_bytes(u).c_str());
    }
    const float pane_h = ImGui::GetTextLineHeightWithSpacing() * 14;
    ImGui::BeginChild("folders", ImVec2(ImGui::GetContentRegionAvail().x * 0.28f, pane_h),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX);
    explorer_tree(m, ui);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("files", ImVec2(0, pane_h));
    explorer_listing(m, ui);
    ImGui::EndChild();
    if (ui.explorer_reveal) {
        ImGui::SetScrollHereY(0.0f);
        ui.explorer_reveal = false;
    }
    if (ImGui::TreeNodeEx(T("Entry details"), ImGuiTreeNodeFlags_DefaultOpen)) {
        explorer_details(m, ui);
        ImGui::TreePop();
    }

    ImGui::SeparatorText(T("Extraction"));
    auto& o = m.extract_options;
    path_input(T("Destination"), o.destination);
    ImGui::SameLine();
    if (ImGui::Button(T("Browse...##dest")))
        platform.open_folders([&m](const auto& p) {
            if (!p.empty())
                // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
                m.post([p](Model& mm) { mm.extract_options.destination = p.front(); });
        });
    const char* existing[] = {T("Stop: report as failure"), T("Skip existing files"),
                              T("Overwrite existing files"), T("Resume: keep files already restored")};
    int ex = static_cast<int>(o.existing);
    if (ImGui::Combo(T("Existing files"), &ex, existing, 4))
        o.existing = static_cast<engine::ExistingPolicy>(ex);
    help_marker(
        T("Resume keeps a file whose size and content digest match the archive (its metadata is still "
          "restored) and replaces anything else. Files are renamed into place only when complete."));
    const char* names[] = {T("Reject"), T("Rename safely")};
    int nm = static_cast<int>(o.names);
    if (ImGui::Combo(T("Unsafe names"), &nm, names, 2))
        o.names = static_cast<engine::NamePolicy>(nm);
    help_marker(T("Names this system cannot hold safely: '..', device names such as CON, stream syntax, "
                  "reserved characters."));
    const char* coll[] = {T("Reject"), T("Rename with a number")};
    int co = static_cast<int>(o.collisions);
    if (ImGui::Combo(T("Name collisions"), &co, coll, 2))
        o.collisions = static_cast<engine::CollisionPolicy>(co);
    const char* links[] = {T("Do not create (hard links become copies)"), T("Create as recorded")};
    int li = static_cast<int>(o.links);
    if (ImGui::Combo(T("Links"), &li, links, 2))
        o.links = static_cast<engine::LinkPolicy>(li);
    ImGui::Checkbox(T("Timestamps"), &o.metadata.timestamps);
    ImGui::SameLine();
    ImGui::Checkbox(T("Attributes"), &o.metadata.attributes);
    ImGui::SameLine();
    ImGui::Checkbox(T("Alternate streams"), &o.alt_streams);
    ImGui::SameLine();
    ImGui::Checkbox(T("Access control and owner"), &o.metadata.security);
    help_marker(T("Off by default: restoring security descriptors can grant or remove access and may need "
                  "privileges."));
    ImGui::Checkbox(T("Continue past failures"), &o.continue_on_error);
    ImGui::SameLine();
    ImGui::Checkbox(T("Dry run (check only)"), &o.dry_run);
    ImGui::Checkbox(T("Check free space first"), &o.check_free_space);
    ImGui::SetItemTooltip("%s",
                          T("Refuse an archive that would write more than the destination has free, before "
                            "anything is written (archive bombs)."));
    int mem_mib = static_cast<int>(std::min<std::uint64_t>(o.limits.max_block_memory >> 20, 1u << 20));
    if (ImGui::InputInt(T("Decode memory limit (MiB)"), &mem_mib, 256, 1024) && mem_mib > 0)
        o.limits.max_block_memory = static_cast<std::uint64_t>(mem_mib) << 20;
    if (ImGui::TreeNode(T("Advanced reader safety limits"))) {
        int idx_mib = static_cast<int>(std::clamp<std::uint64_t>(o.limits.max_index_raw >> 20, 1u,
                                                                 archive::limits::max_index_raw >> 20));
        if (ImGui::InputInt(T("Index memory limit (MiB)"), &idx_mib, 32, 128)) {
            idx_mib = std::clamp(idx_mib, 1, static_cast<int>(archive::limits::max_index_raw >> 20));
            o.limits.max_index_raw = static_cast<std::uint64_t>(idx_mib) << 20;
        }
        int chunk_ref_m = static_cast<int>(
            std::clamp<std::uint64_t>(o.limits.max_chunk_references / 1'000'000ull, 1u, 1000u));
        if (ImGui::InputInt(T("Chunk reference limit (millions)"), &chunk_ref_m, 1, 10)) {
            chunk_ref_m = std::clamp(chunk_ref_m, 1, 1000);
            o.limits.max_chunk_references = static_cast<std::uint64_t>(chunk_ref_m) * 1'000'000ull;
        }
        int kdf_mib = static_cast<int>(std::clamp<std::uint64_t>(o.limits.max_kdf_memory >> 20, 16u, 4096u));
        if (ImGui::InputInt(T("Key derivation memory limit (MiB)"), &kdf_mib, 64, 256)) {
            kdf_mib = std::clamp(kdf_mib, 16, 4096);
            o.limits.max_kdf_memory = static_cast<std::uint64_t>(kdf_mib) << 20;
        }
        ImGui::TreePop();
    }
    const bool any_selected = std::find(m.selected.begin(), m.selected.end(), true) != m.selected.end();
    if (ImGui::Button(T("Extract all")))
        trigger_extract_all(m, ui);
    ImGui::SameLine();
    ImGui::BeginDisabled(!any_selected);
    if (ImGui::Button(T("Extract selected"))) {
        if (o.existing == engine::ExistingPolicy::overwrite && !o.dry_run) {
            ui.confirm_overwrite_extract = true;
            ui.confirm_overwrite_extract_selected = true;
        } else if (m.start_extract(true))
            ui.extract_reveal = m.extract_generation() + 1;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(T("Verify")))
        m.start_verify(false);
    ImGui::SameLine();
    if (ImGui::Button(T("Quick structure check")))
        m.start_verify(true);
    progress_panel(m, JobKind::extract);
    progress_panel(m, JobKind::verify);

    if (const auto& r = m.last_verify()) {
        ImGui::SeparatorText(T("Verification"));
        ImGui::TextColored(r->ok() ? col_success() : col_error(), "%s", r->ok() ? T("Passed") : T("FAILED"));
        ImGui::Text("%llu %s, %llu %s, %s", static_cast<unsigned long long>(r->entries_checked), T("entries"),
                    static_cast<unsigned long long>(r->blocks_checked), T("blocks"),
                    format_bytes(r->bytes_checked).c_str());
        if (r->affected_entries || m.problem_entries())
            ImGui::TextColored(problem_color(), "%llu %s",
                               static_cast<unsigned long long>(m.problem_entries()),
                               T("entries marked in the listing"));
        for (std::size_t k = 0; k < r->problems.size(); ++k) {
            const auto& p = r->problems[k];
            ImGui::PushID(static_cast<int>(k));
            ImGui::Bullet();
            if (ImGui::Selectable(std::format("{}: {}", p.path, p.message).c_str())) {
                const auto& es = m.entries();
                const auto colon = p.path.rfind(':');
                for (std::size_t i = 0; i < es.size(); ++i)
                    if (es[i].path == p.path ||
                        (colon != std::string::npos && es[i].path == p.path.substr(0, colon))) {
                        explorer_show(m, ui, i);
                        break;
                    }
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", T("Show the entry in the explorer"));
            ImGui::PopID();
        }
    }
    if (const auto& r = m.last_extract()) {
        ImGui::SeparatorText(r->dry_run ? T("Dry run result") : T("Extraction result"));
        if (ui.extract_reveal && m.extract_generation() >= ui.extract_reveal) {
            ImGui::SetScrollHereY(0.0f);
            ui.extract_reveal = 0;
        }
        ImGui::Text("%s: %llu   %s: %llu   %s: %s   %.2f s", T("Files"),
                    static_cast<unsigned long long>(r->files), T("Folders"),
                    static_cast<unsigned long long>(r->directories), T("Written"),
                    format_bytes(r->bytes_written).c_str(), r->seconds);
        if (r->reencoded)
            ImGui::TextWrapped("%llu %s", static_cast<unsigned long long>(r->reencoded),
                               T("files restored as content-identical re-encodings of their originals"));
        // Per-item results, filtered by outcome.
        const ImVec4 outcome_color[engine::kItemOutcomes] = {col_success(), col_warning(), col_info(),
                                                             col_error(), col_muted()};
        for (std::size_t k = 0; k < engine::kItemOutcomes; ++k) {
            const auto outcome = static_cast<engine::ItemOutcome>(k);
            const auto n = r->count(outcome);
            if (n == 0 && outcome == engine::ItemOutcome::not_reached)
                continue;
            if (k)
                ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, outcome_color[k]);
            ImGui::Checkbox(
                std::format("{} ({})##outcome{}", T(engine::item_outcome_name(outcome)), n, k).c_str(),
                &ui.extract_show[k]);
            ImGui::PopStyleColor();
        }
        ui.extract_rows.clear();
        for (std::size_t k = 0; k < r->items.size(); ++k)
            if (ui.extract_show[static_cast<std::size_t>(r->items[k].outcome)])
                ui.extract_rows.push_back(k);
        if (ImGui::BeginTable("results", 4,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                              ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 8))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn(T("Item"), ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn(T("Type"), ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn(T("Result"), ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn(T("Details"), ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();
            ImGuiListClipper clip;
            clip.Begin(static_cast<int>(ui.extract_rows.size()));
            while (clip.Step())
                for (int row = clip.DisplayStart; row < clip.DisplayEnd; ++row) {
                    const std::size_t k = ui.extract_rows[static_cast<std::size_t>(row)];
                    const auto& x = r->items[k];
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::PushID(row);
                    if (ImGui::Selectable(x.path.c_str(), false, ImGuiSelectableFlags_SpanAllColumns) &&
                        x.entry < m.entries().size())
                        explorer_show(m, ui, static_cast<std::size_t>(x.entry));
                    ImGui::PopID();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(type_label(x.type));
                    ImGui::TableNextColumn();
                    ImGui::TextColored(outcome_color[static_cast<std::size_t>(x.outcome)], "%s",
                                       T(engine::item_outcome_name(x.outcome)));
                    ImGui::TableNextColumn();
                    if (k < m.extract_notes().size())
                        ImGui::TextUnformatted(m.extract_notes()[k].c_str());
                }
            ImGui::EndTable();
        }
        if (ImGui::Button(T("Export report...")))
            platform.save_report(
                [&m](const auto& p) {
                    if (p.empty())
                        return;
                    // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
                    m.post([p](Model& mm) {
                        if (auto s2 = mm.export_extract_report(p.front()); !s2)
                            mm.message(Level::error, s2.error().message);
                        else
                            mm.message(Level::info, "Report written to " + utf8_from_path(p.front()));
                    });
                },
                m.archive_path().parent_path() / "extraction-report.json");
        ImGui::SameLine();
        if (ImGui::Button(T("Show destination")))
            platform.reveal(r->destination);
    }
    ImGui::End();
}

// MiB setting where 0 means automatic or unlimited (`zero` names it).
bool mib_control(const char* label, std::uint64_t& v, std::uint64_t max, const char* zero, const char* help) {
    const std::uint64_t lo = 0;
    const bool changed = ImGui::DragScalar(label, ImGuiDataType_U64, &v, 4.0f, &lo, &max,
                                           v == 0 ? zero : "%llu MiB", ImGuiSliderFlags_AlwaysClamp);
    help_marker(help);
    return changed;
}

bool u32_control(const char* label, std::uint32_t& v, std::uint32_t lo, std::uint32_t hi, const char* fmt,
                 const char* zero, const char* help) {
    const bool changed = ImGui::DragScalar(label, ImGuiDataType_U32, &v, 0.25f, &lo, &hi,
                                           v == 0 && zero ? zero : fmt, ImGuiSliderFlags_AlwaysClamp);
    help_marker(help);
    return changed;
}

void issue_lines(const std::vector<config::Issue>& issues) {
    for (const auto& i : issues)
        ImGui::TextColored(i.severity == config::Severity::error ? col_error() : col_warning(), "%s %s: %s",
                           i.severity == config::Severity::error ? T("Error") : T("Warning"), i.path.c_str(),
                           i.message.c_str());
}

void resources_panel(Model& m, UiState& ui) {
    if (ui.focus_resources) {
        ImGui::SetNextWindowFocus();
        ui.focus_resources = false;
    }
    if (!ImGui::Begin(T("Resources"))) {
        ImGui::End();
        return;
    }
    auto& t = m.tuning;
    ImGui::TextUnformatted(T("Presets:"));
    for (const auto p : {ResourcePreset::automatic, ResourcePreset::low_memory, ResourcePreset::workstation,
                         ResourcePreset::server}) {
        ImGui::SameLine();
        if (ImGui::SmallButton(T(resource_preset_name(p))))
            m.apply_preset(p);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!m.tuning_modified());
    if (ImGui::SmallButton(T("Reset to profile")))
        m.reset_tuning();
    ImGui::EndDisabled();

    ImGui::SeparatorText(T("Processing"));
    int threads = static_cast<int>(m.threads);
    if (ImGui::SliderInt(T("CPU threads"), &threads, 0,
                         static_cast<int>(std::max(1u, std::thread::hardware_concurrency())),
                         threads == 0 ? T("automatic") : "%d", ImGuiSliderFlags_AlwaysClamp))
        m.threads = static_cast<unsigned>(threads);
    help_marker(T("Blocks compressed at the same time. Automatic uses every logical processor."));
    u32_control(T("Concurrent candidate evaluations"), t.optimization.max_concurrent_candidates, 1, 16, "%u",
                nullptr,
                T("Candidate codecs tried in parallel inside one block. Multiplies memory use per block."));

    ImGui::SeparatorText(T("Memory and storage"));
    mib_control(T("Maximum total memory"), t.resources.max_memory_mib, 1u << 20, T("automatic (2 GiB)"),
                T("Budget for open and in-flight blocks. Fewer blocks run at once when it is small."));
    mib_control(
        T("Maximum memory per task"), t.resources.max_task_memory_mib, 1u << 20, T("automatic"),
        T("Memory one block may use while its candidates are compressed. Must hold three solid blocks; "
          "limits how many candidates are compressed in full."));
    mib_control(
        T("Maximum decoder memory"), t.resources.max_decode_memory_mib, 1u << 20, T("unlimited"),
        T("Largest memory any block may require to extract. Codecs needing more are not considered, so the "
          "archive can be extracted on smaller machines."));
    mib_control(
        T("Maximum dictionary size"), t.resources.max_dictionary_mib, 1u << 16, T("codec settings"),
        T("Caps codec windows and dictionaries; parameters are lowered to fit, or the codec is skipped."));
    mib_control(
        T("Maximum temporary disk usage"), t.resources.max_temp_storage_mib, 1u << 24, T("unlimited"),
        T("The archive's temporary file may not grow beyond this; the job fails and writes nothing."));

    ImGui::SeparatorText(T("Time"));
    u32_control(T("Compression deadline"), t.optimization.time_budget_seconds, 0, 864000, "%u s", T("none"),
                T("Soft budget: after 80% of it, blocks evaluate fewer candidates. Ignored by deterministic "
                  "output."));
    ImGui::Checkbox(T("Hard limit (cancel and write nothing when reached)"), &t.optimization.hard_time_limit);
    u32_control(T("Candidate evaluation deadline"), t.optimization.candidate_deadline_ms, 0, 3600000, "%u ms",
                T("none"), T("Per block: once passed, no further candidate trials start."));
    u32_control(
        T("Per-file processing deadline"), t.resources.item_deadline_seconds, 0, 86400, "%u s", T("none"),
        T("No further stream transform or container split is attempted on a file after this long; its "
          "remaining parts are stored as they are. Ignored by deterministic output."));

    ImGui::SeparatorText(T("Nested content"));
    u32_control(
        T("Maximum nested archive depth"), t.resources.max_nesting_depth, 0, 16, "%u",
        T("no stream transforms"),
        T("How deep containers and compressed streams inside a file are opened: 1 = only the file itself, "
          "2 = also what that reveals, and so on."));
    u32_control(T("Maximum decompression expansion"), t.resources.max_expansion_ratio, 1, 1024, "%u x",
                nullptr,
                T("Everything opened inside a file may total at most this many times the file's size."));
    {
        const std::uint64_t lo = 16, hi = 2048;
        ImGui::DragScalar(T("Maximum expanded size per file"), ImGuiDataType_U64,
                          &t.resources.max_expanded_mib, 4.0f, &lo, &hi, "%llu MiB",
                          ImGuiSliderFlags_AlwaysClamp);
        help_marker(
            T("A file and everything opened inside it may total at most this; it is held in memory while "
              "the file is archived and extracted."));
    }

    ImGui::SeparatorText(T("Blocks"));
    ImGui::Checkbox(T("Solid compression"), &t.solid.enabled);
    help_marker(T("Files share blocks so that redundancy between them is found. Off: 1 MiB blocks."));
    ImGui::BeginDisabled(!t.solid.enabled);
    int block = static_cast<int>(t.solid.block_mib);
    if (ImGui::SliderInt(T("Maximum solid block size"), &block, 1, 4095, "%d MiB",
                         ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp))
        t.solid.block_mib = static_cast<std::uint32_t>(block);
    help_marker(T("Larger blocks find more redundancy but need more memory and decode as one unit."));
    ImGui::Checkbox(T("Group similar content in separate blocks"), &t.solid.group_by_type);
    ImGui::EndDisabled();
    ImGui::Checkbox(T("Second copy of the index"), &t.redundant_index);
    help_marker(T("The archive stays readable when its index is damaged; costs the index's size again."));

    ImGui::SeparatorText(T("Deduplication"));
    ImGui::Checkbox(T("Store repeated content once"), &t.deduplication.enabled);
    help_marker(
        T("Identical files, and with chunking identical pieces of files, are stored once and referenced; "
          "equality is decided by BLAKE3-256 digests."));
    ImGui::BeginDisabled(!t.deduplication.enabled);
    {
        static constexpr std::pair<const char*, const char*> kChunking[] = {
            {"fastcdc", "content-defined chunks: repeats are found even when data shifts"},
            {"fixed", "equal-size chunks: cheaper, finds repeats only at the same alignment"},
            {"whole-file",
             "identical files only: no chunk references, extraction never jumps between blocks"}};
        if (ImGui::BeginCombo(T("Chunking"), t.deduplication.chunking.c_str())) {
            for (const auto& [key, what] : kChunking) {
                if (ImGui::Selectable(key, t.deduplication.chunking == key))
                    t.deduplication.chunking = key;
                ImGui::SetItemTooltip("%s", T(what));
            }
            ImGui::EndCombo();
        }
        ImGui::BeginDisabled(t.deduplication.chunking == "whole-file");
        u32_control(T("Average chunk size"), t.deduplication.average_chunk_kib, 4, 4096, "%u KiB", nullptr,
                    T("Smaller chunks find more repeats but add an index record per chunk."));
        ImGui::EndDisabled();
        static constexpr std::pair<const char*, const char*> kScope[] = {
            {"archive", "repeats are found anywhere in the archive"},
            {"group", "only within the same content group: a file never needs another group's blocks"},
            {"file", "only within the same file"}};
        if (ImGui::BeginCombo(T("Scope"), t.deduplication.scope.c_str())) {
            for (const auto& [key, what] : kScope) {
                if (ImGui::Selectable(key, t.deduplication.scope == key))
                    t.deduplication.scope = key;
                ImGui::SetItemTooltip("%s", T(what));
            }
            ImGui::EndCombo();
        }
        help_marker(
            T("A narrower scope keeps a file's data in fewer blocks (faster single-file extraction) at the "
              "cost of repeats that are stored again."));
    }
    ImGui::EndDisabled();

    ImGui::SeparatorText(T("Similarity and delta coding"));
    ImGui::BeginDisabled(t.deduplication.scope == "file");
    ImGui::Checkbox(T("Delta-code files similar to earlier ones"), &t.deduplication.similarity_detection);
    help_marker(
        T("A file of 64 KiB or more that resembles an earlier one is stored in a block of its own that "
          "Zstandard compresses against the earlier file, when a quick test shows savings. Extracting it "
          "then also decodes the earlier file. Not with the file scope; needs analysis depth 1 or more."));
    ImGui::BeginDisabled(!t.deduplication.similarity_detection);
    u32_control(T("Similarity threshold"), t.deduplication.similarity_threshold, 1, 100, "%u%%", nullptr,
                T("Estimated share of content features two files must have in common."));
    u32_control(T("Delta chain depth"), t.deduplication.max_delta_depth, 1, 8, "%u", nullptr,
                T("How many files extracting one may have to decode first (a delta of a delta ...)."));
    ImGui::EndDisabled();
    ImGui::EndDisabled();

    ImGui::SeparatorText(T("Shared dictionaries"));
    ImGui::Checkbox(T("Train a dictionary per content group"), &t.dictionaries.enabled);
    help_marker(
        T("A dictionary trained from a group's first block is stored once and read by Zstandard and LZ4 in "
          "the group's later blocks, only when its measured savings exceed its own size. Needs analysis "
          "depth 1 or more."));
    ImGui::BeginDisabled(!t.dictionaries.enabled);
    u32_control(T("Dictionary size"), t.dictionaries.size_kib, 4, 1024, "%u KiB", nullptr,
                T("Larger dictionaries hold more shared strings but cost more to store and train."));
    {
        static const char* efforts[] = {"1: fast (FastCover, coarse)", "2: normal (FastCover)",
                                        "3: thorough (COVER for text)"};
        int effort = static_cast<int>(std::clamp<std::uint32_t>(t.dictionaries.training_effort, 1, 3)) - 1;
        if (ImGui::Combo(T("Training effort"), &effort, efforts, 3))
            t.dictionaries.training_effort = static_cast<std::uint32_t>(effort + 1);
    }
    ImGui::EndDisabled();

    ImGui::SeparatorText(T("Objective and priorities"));
    const std::string cur(config::objective_name(t.optimization.objective));
    if (ImGui::BeginCombo(T("Objective"), cur.c_str())) {
        for (const auto o : config::kAllObjectives) {
            const std::string label(config::objective_name(o));
            if (ImGui::Selectable(label.c_str(), o == t.optimization.objective))
                t.optimization.objective = o;
        }
        ImGui::EndCombo();
    }
    {
        Model& mm = m;
        if (auto p = mm.effective_profile()) {
            const auto cfg = engine::make_optimizer_config(*p, true, std::chrono::steady_clock::now());
            ImGui::TextDisabled("%s", engine::objective_formula(cfg).c_str());
        }
    }
    static const char* depths[] = {"0: modeled only", "1: sample", "2: trial and explore", "3: exhaustive"};
    int depth = static_cast<int>(std::min<std::uint32_t>(t.optimization.analysis_depth, 3));
    if (ImGui::Combo(T("Analysis depth"), &depth, depths, 4))
        t.optimization.analysis_depth = static_cast<std::uint32_t>(depth);
    u32_control(T("Maximum candidates per block"), t.optimization.max_candidates, 1, 64, "%u", nullptr,
                T("Codec configurations considered for each block, most promising first."));
    u32_control(T("Minimum net savings"), t.optimization.min_savings_percent, 0, 99, "%u%%", T("any"),
                T("A block is stored uncompressed unless the best codec saves at least this much."));
    ImGui::Checkbox(T("Keep a transformed file only when it is smaller"), &t.optimization.transform_guard);
    ImGui::SetItemTooltip("%s",
                          T("A file goes through its stream transforms only when its parts are estimated "
                            "smaller than the file as it is; otherwise it is stored as it is."));
    static const char* fidelities[] = {"bytes: the original bytes", "content: same image data"};
    int fidelity = t.optimization.fidelity == config::Fidelity::content ? 1 : 0;
    if (ImGui::Combo(T("Fidelity"), &fidelity, fidelities, 2))
        t.optimization.fidelity = fidelity ? config::Fidelity::content : config::Fidelity::bytes;
    ImGui::SetItemTooltip(
        "%s", T("Content: a PNG file whose image data zlib cannot reproduce may be stored with "
                "that data deflated again when that is smaller; extraction then restores the same "
                "image data, not the same bytes. Every built-in profile restores the bytes."));
    bool has_target = t.optimization.target_archive_ratio.has_value();
    if (ImGui::Checkbox(T("Target archive ratio"), &has_target))
        t.optimization.target_archive_ratio = has_target ? std::optional<double>(0.5) : std::nullopt;
    if (t.optimization.target_archive_ratio) {
        float r = static_cast<float>(*t.optimization.target_archive_ratio);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
        if (ImGui::SliderFloat("##target", &r, 0.01f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp))
            t.optimization.target_archive_ratio = r;
        ImGui::Checkbox(T("Best effort (otherwise fail before writing a larger archive)"),
                        &t.optimization.target_is_best_effort);
    }
    ImGui::TextUnformatted(T("Priorities (used by the custom objective):"));
    u32_control(T("Archive size"), t.optimization.weights.size, 0, 100, "%u", nullptr,
                T("Weight of the stored size."));
    u32_control(T("Compression speed"), t.optimization.weights.compression_speed, 0, 100, "%u", nullptr,
                T("Weight of the modeled compression time."));
    u32_control(T("Decompression speed"), t.optimization.weights.decompression_speed, 0, 100, "%u", nullptr,
                T("Weight of the modeled extraction time."));
    u32_control(T("Decoder memory"), t.optimization.weights.memory, 0, 100, "%u", nullptr,
                T("Weight of the memory a block needs to extract."));
    const auto issues = m.tuning_issues();
    if (!issues.empty())
        ImGui::SeparatorText(T("Warnings"));
    issue_lines(issues);
    ImGui::End();
}

const char* lane_source(const engine::LaneEstimate& l) {
    return l.exact ? "measured: every block" : l.measured ? "measured: samples" : "heuristic";
}

void decision_tree(const engine::BlockDecision& d) {
    if (!ImGui::TreeNode(&d, "sample %llu: %s, %s -> %s (%s)", static_cast<unsigned long long>(d.block),
                         d.lane.c_str(), format_bytes(d.raw_size).c_str(),
                         format_bytes(d.stored_cost).c_str(), engine::chosen_text(d).c_str()))
        return;
    ImGui::TextWrapped("%s", d.reason.c_str());
    if (ImGui::BeginTable("cands", 5,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn(T("Candidate"));
        ImGui::TableSetupColumn(T("Stage"));
        ImGui::TableSetupColumn(T("Sample"));
        ImGui::TableSetupColumn(T("Stored cost"));
        ImGui::TableSetupColumn(T("Note"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        for (const auto& c : d.candidates) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(c.method.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(c.stage.c_str());
            ImGui::TableNextColumn();
            if (c.sample_in)
                ImGui::Text("%s -> %s", format_bytes(c.sample_in).c_str(),
                            format_bytes(c.sample_out).c_str());
            ImGui::TableNextColumn();
            if (c.stored_cost)
                ImGui::Text("%s (%s)", format_bytes(c.stored_cost).c_str(),
                            c.measured ? T("measured") : T("estimated"));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(c.note.c_str());
        }
        ImGui::EndTable();
    }
    ImGui::TreePop();
}

// Format policies (D-0041): the working profile's rules with
// their priorities, the rules it inherits, a form adding rules, and the
// rule tester explaining which rules apply to a path and which are overridden.
void policy_panel(Model& m, UiState& ui) {
    if (ui.focus_policies) {
        ImGui::SetNextWindowFocus();
        ui.focus_policies = false;
    }
    if (!ImGui::Begin(T("Format policies"))) {
        ImGui::End();
        return;
    }
    auto& rules = m.tuning.format_rules;
    ImGui::TextWrapped(
        "%s", T("Rules are evaluated by priority, higher first, then in list order. Each aspect "
                "(inclusion, method, transforms, solid group) is decided by the first matching rule; "
                "later matches of that aspect are overridden. Patterns: a file-name glob (*.log), "
                "path:<glob>, dir:<glob> (a folder and everything below it), type:<format, category, or "
                "group>, mime:<glob>. Excluded items are listed in the job report."));
    {
        const char* none = T("(none)");
        const std::string cur =
            m.tuning.format_rules_from.empty() ? std::string(none) : m.tuning.format_rules_from;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
        if (ImGui::BeginCombo(T("Inherit rules from"), cur.c_str())) {
            if (ImGui::Selectable(none, m.tuning.format_rules_from.empty()))
                m.tuning.format_rules_from.clear();
            for (const auto& p : m.profiles())
                if (p.name != m.profile_name() &&
                    ImGui::Selectable(p.name.c_str(), p.name == m.tuning.format_rules_from))
                    m.tuning.format_rules_from = p.name;
            ImGui::EndCombo();
        }
        help_marker(
            T("That profile's rules follow these, then its own base's; at equal priority these come first."));
    }
    const auto job = m.job_profile();
    std::optional<std::size_t> up, down, remove;
    if (ImGui::BeginTable("rules", 5,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn("#");
        ImGui::TableSetupColumn(T("Pattern"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(T("Action"));
        ImGui::TableSetupColumn(T("Priority"));
        ImGui::TableSetupColumn("");
        ImGui::TableHeadersRow();
        for (std::size_t i = 0; i < rules.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%zu", i + 1);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(rules[i].pattern.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(rules[i].action.c_str());
            ImGui::TableNextColumn();
            int pr = rules[i].priority;
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4);
            if (ImGui::InputInt("##priority", &pr, 0))
                rules[i].priority = std::clamp(pr, -config::kMaxRulePriority, config::kMaxRulePriority);
            ImGui::TableNextColumn();
            if (i > 0 && ImGui::SmallButton(T("Up")))
                up = i;
            ImGui::SameLine();
            if (i + 1 < rules.size() && ImGui::SmallButton(T("Down")))
                down = i;
            ImGui::SameLine();
            if (ImGui::SmallButton(T("Remove")))
                remove = i;
            ImGui::PopID();
        }
        // Inherited rules follow, read-only.
        if (job)
            for (std::size_t i = rules.size(); i < job->format_rules.size(); ++i) {
                const auto& r = job->format_rules[i];
                ImGui::TableNextRow();
                ImGui::BeginDisabled();
                ImGui::TableNextColumn();
                ImGui::Text("%zu", i + 1);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(r.pattern.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(r.action.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%d", r.priority);
                ImGui::TableNextColumn();
                ImGui::Text("%s %s", T("from"), r.inherited_from.c_str());
                ImGui::EndDisabled();
            }
        ImGui::EndTable();
    }
    if (up)
        std::swap(rules[*up], rules[*up - 1]);
    if (down)
        std::swap(rules[*down], rules[*down + 1]);
    if (remove)
        rules.erase(rules.begin() + static_cast<std::ptrdiff_t>(*remove));
    if (!job)
        ImGui::TextColored(col_error(), "%s", job.error().message.c_str());
    for (const auto& i : m.tuning_issues())
        if (i.path.starts_with("format_rules"))
            ImGui::TextColored(i.severity == config::Severity::error ? col_error() : col_warning(), "%s: %s",
                               i.path.c_str(), i.message.c_str());

    ImGui::SeparatorText(T("Add a rule"));
    static const char* kinds[] = {"exclude", "include",       "auto",   "store",
                                  "codec:",  "no_transforms", "depth:", "solid:"};
    ui.rule_action = std::clamp(ui.rule_action, 0, 7);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
    ImGui::InputTextWithHint("##pattern", "*.tmp, dir:build, type:text, mime:audio/*", ui.rule_pattern,
                             sizeof ui.rule_pattern);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
    ImGui::Combo("##kind", &ui.rule_action, kinds, 8);
    const std::string kind = kinds[ui.rule_action];
    if (kind == "codec:") {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
        if (ImGui::BeginCombo("##codec", ui.rule_value[0] ? ui.rule_value : T("codec"))) {
            for (const auto& k : codec_keys("", CodecGroup::all))
                if (const auto* e = Registry::instance().find(k);
                    e && e->availability == Availability::available)
                    if (ImGui::Selectable(k.c_str(), k == ui.rule_value))
                        (void)std::snprintf(ui.rule_value, sizeof ui.rule_value, "%s", k.c_str());
            ImGui::EndCombo();
        }
    } else if (kind == "depth:") {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4);
        ImGui::InputTextWithHint("##levels", T("levels"), ui.rule_value, 3, ImGuiInputTextFlags_CharsDecimal);
    } else if (kind == "solid:") {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
        ImGui::InputTextWithHint("##group", T("group name"), ui.rule_value, sizeof ui.rule_value);
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4);
    ImGui::InputInt(T("Priority"), &ui.rule_priority, 0);
    ImGui::SameLine();
    const bool needs_value = kind.back() == ':';
    ImGui::BeginDisabled(!ui.rule_pattern[0] || (needs_value && !ui.rule_value[0]));
    if (ImGui::Button(T("Add rule"))) {
        rules.push_back({ui.rule_pattern, needs_value ? kind + ui.rule_value : kind,
                         std::clamp(ui.rule_priority, -config::kMaxRulePriority, config::kMaxRulePriority)});
        ui.rule_pattern[0] = 0;
    }
    ImGui::EndDisabled();

    ImGui::SeparatorText(T("Rule tester"));
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
    ImGui::InputTextWithHint(T("Path in the archive"), "input/build/x.tmp", ui.rule_test,
                             sizeof ui.rule_test);
    ImGui::SameLine();
    ImGui::Checkbox(T("Folder"), &ui.rule_test_dir);
    if (ui.rule_test[0])
        for (const auto& line : m.explain_rules(ui.rule_test, ui.rule_test_dir))
            ImGui::BulletText("%s", line.c_str());
    const auto& a = m.last_analysis();
    if (!a) {
        ImGui::TextDisabled(
            "%s", T("Analyze the inputs in the Strategy planner to test files with their detected types."));
        ImGui::End();
        return;
    }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
    ImGui::InputTextWithHint(T("Analyzed files"), T("part of a path"), ui.rule_files, sizeof ui.rule_files);
    if (ui.rule_files[0]) {
        int shown = 0;
        for (const auto& f : a->records) {
            if (!contains_nocase(f.path, ui.rule_files))
                continue;
            if (ImGui::TreeNodeEx(&f, shown == 0 ? ImGuiTreeNodeFlags_DefaultOpen : 0, "%s  (%s, %s)",
                                  f.path.c_str(), f.classification.format.c_str(),
                                  f.classification.mime.c_str())) {
                for (const auto& line : m.explain_rules(f.path, false, &f.classification))
                    ImGui::BulletText("%s", line.c_str());
                ImGui::TreePop();
            }
            if (++shown == 50) {
                ImGui::TextDisabled("%s", T("(first 50 shown)"));
                break;
            }
        }
        if (!shown)
            ImGui::TextDisabled("%s", T("No analyzed file matches."));
    }
    excluded_list(a->excluded, T("Excluded in the last analysis"));
    ImGui::End();
}

void planner_panel(Model& m, UiState& ui) {
    if (ui.focus_planner) {
        ImGui::SetNextWindowFocus();
        ui.focus_planner = false;
    }
    if (!ImGui::Begin(T("Strategy planner"))) {
        ImGui::End();
        return;
    }
    ImGui::TextWrapped(
        "%s", T("Estimates the archive for the inputs and settings before the job runs. Measured "
                "figures come from compressing samples with the real optimizer; heuristic figures from "
                "format statistics. Estimates are not guarantees."));
    int mib = static_cast<int>(m.sample_mib);
    if (ImGui::SliderInt(T("Sample budget"), &mib, 0, 1024, mib == 0 ? T("heuristics only") : "%d MiB",
                         ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic))
        m.sample_mib = static_cast<std::uint32_t>(mib);
    help_marker(T("Bytes the optimizer compresses per profile. Inputs that fit are estimated exactly."));
    if (ImGui::TreeNode(T("Compare with other profiles"))) {
        for (const auto& p : m.profiles()) {
            if (p.name == m.profile_name())
                continue;
            bool on = std::find(m.compare_profiles.begin(), m.compare_profiles.end(), p.name) !=
                      m.compare_profiles.end();
            if (ImGui::Checkbox(p.name.c_str(), &on)) {
                if (on)
                    m.compare_profiles.push_back(p.name);
                else
                    std::erase(m.compare_profiles, p.name);
            }
        }
        ImGui::TreePop();
    }
    ImGui::BeginDisabled(m.inputs().empty());
    if (ImGui::Button(T("Analyze"), ImVec2(ImGui::GetFontSize() * 10, 0)))
        m.start_analyze();
    ImGui::EndDisabled();
    if (m.inputs().empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", T("Add inputs in the Create archive panel."));
    }
    progress_panel(m, JobKind::analyze);
    const auto& r = m.last_analysis();
    if (!r) {
        ImGui::End();
        return;
    }
    if (m.analysis_stale())
        ImGui::TextColored(col_warning(), "%s",
                           T("Settings or inputs changed since this analysis; analyze again."));
    ImGui::Text("%llu %s, %llu %s, %s; %s %.2f s", static_cast<unsigned long long>(r->files), T("files"),
                static_cast<unsigned long long>(r->directories), T("folders"), format_bytes(r->bytes).c_str(),
                T("analyzed in"), r->seconds);

    ImGui::SeparatorText(T("Estimates"));
    if (ImGui::BeginTable("est", 9,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        for (const char* h : {"Profile", "Expected", "Range", "Ratio", "Confidence", "Compression",
                              "Extraction", "Peak memory", "Temporary disk"})
            ImGui::TableSetupColumn(T(h));
        ImGui::TableHeadersRow();
        for (const auto& e : r->estimates) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(e.profile.c_str());
            if (ImGui::BeginItemTooltip()) {
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 40);
                ImGui::TextWrapped("%s: %s", T("Size"), e.basis.c_str());
                ImGui::TextWrapped("%s: %s", T("Time"), e.time_basis.c_str());
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(format_bytes(e.size_expected).c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%s - %s", format_bytes(e.size_low).c_str(), format_bytes(e.size_high).c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%.1f%%", e.input_bytes ? 100.0 * static_cast<double>(e.size_expected) /
                                                      static_cast<double>(e.input_bytes)
                                                : 0.0);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(e.confidence.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(format_duration(e.compress_seconds).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(format_duration(e.extract_seconds).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(format_bytes(e.peak_memory).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(format_bytes(e.temp_storage).c_str());
        }
        ImGui::EndTable();
    }
    for (const auto& e : r->estimates) {
        if (!ImGui::TreeNode(&e, "%s", e.profile.c_str()))
            continue;
        ImGui::TextWrapped("%s: %s", T("Objective"), e.objective.c_str());
        std::string codecs;
        for (const auto& c : e.codecs)
            codecs += (codecs.empty() ? "" : ", ") + c;
        ImGui::TextWrapped("%s: %s", T("Enabled codecs"), codecs.c_str());
        if (e.target)
            ImGui::TextWrapped("%s: %s", T("Target ratio"), e.target->c_str());
        ImGui::TextWrapped("%s: %s", T("Size"), e.basis.c_str());
        if (ImGui::BeginTable("lanes", 5,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_SizingFixedFit)) {
            for (const char* h : {"Lane", "Bytes", "Ratio", "Range", "Source"})
                ImGui::TableSetupColumn(T(h));
            ImGui::TableHeadersRow();
            for (const auto& l : e.lanes) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(l.lane.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(format_bytes(l.bytes).c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%.3f", l.ratio);
                ImGui::TableNextColumn();
                ImGui::Text("%.3f - %.3f", l.ratio_low, l.ratio_high);
                ImGui::TableNextColumn();
                if (l.measured)
                    ImGui::Text("%s (%zu x %s)", T(lane_source(l)), l.samples,
                                format_bytes(l.sample_block).c_str());
                else
                    ImGui::TextColored(col_warning(), "%s", T(lane_source(l)));
            }
            ImGui::EndTable();
        }
        for (const auto& [method, bytes] : e.methods)
            ImGui::BulletText("%s: %s", method.c_str(), format_bytes(bytes).c_str());
        if (!e.sample_decisions.empty() && ImGui::TreeNode(T("Candidate strategies per sample"))) {
            for (const auto& d : e.sample_decisions)
                decision_tree(d);
            ImGui::TreePop();
        }
        ImGui::TreePop();
    }

    ImGui::SeparatorText(T("Formats and strategy overrides"));
    std::vector<std::string> actions = {"auto", "store"};
    for (const auto& [key, c] : m.codecs)
        if (const auto* e = Registry::instance().find(key); e && e->availability == Availability::available)
            actions.push_back("codec:" + key);
    if (ImGui::BeginTable("formats", 7,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        for (const char* h : {"Format", "Files", "Bytes", "Entropy", "Compressibility",
                              "Proposed transformations", "Strategy"})
            ImGui::TableSetupColumn(T(h));
        ImGui::TableHeadersRow();
        for (const auto& f : r->formats) {
            ImGui::PushID(f.format.c_str());
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(f.format.c_str());
            ImGui::SetItemTooltip("%s (%s)", f.description.c_str(), f.category.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%llu", static_cast<unsigned long long>(f.files));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(format_bytes(f.bytes).c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%.2f", f.entropy);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(f.compressibility.c_str());
            ImGui::TableNextColumn();
            std::string tr;
            for (const auto& x : f.transforms)
                tr += (tr.empty() ? "" : "; ") + x;
            ImGui::TextUnformatted(tr.empty() ? "-" : tr.c_str());
            ImGui::TableNextColumn();
            const std::string cur = m.format_override(f.format);
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9);
            if (ImGui::BeginCombo("##ovr", cur.c_str())) {
                for (const auto& act : actions)
                    if (ImGui::Selectable(act.c_str(), act == cur))
                        m.override_format(f.format, act);
                ImGui::EndCombo();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (ImGui::Button(T("Format policies...")))
        ui.focus_policies = true;
    ImGui::SeparatorText(T("Potential duplicates"));
    ImGui::Text("%zu %s, %s %s", r->duplicates.size(), T("groups"), format_bytes(r->duplicate_bytes).c_str(),
                T("would be stored again without deduplication"));
    for (std::size_t i = 0; i < r->duplicates.size() && i < 50; ++i) {
        const auto& d = r->duplicates[i];
        if (ImGui::TreeNode(&d, "%zu x %s (%s)", d.paths.size(), format_bytes(d.size).c_str(),
                            d.exact ? T("identical content") : T("same size, head, and tail"))) {
            for (const auto& p : d.paths)
                ImGui::BulletText("%s", p.c_str());
            ImGui::TreePop();
        }
    }
    if (ImGui::TreeNode(T("Size distribution"))) {
        for (const auto& b : r->size_distribution)
            if (b.files)
                ImGui::BulletText("%s: %llu %s, %s", b.range.c_str(),
                                  static_cast<unsigned long long>(b.files), T("files"),
                                  format_bytes(b.bytes).c_str());
        ImGui::TreePop();
    }
    ImGui::Separator();
    const auto ready = m.create_readiness();
    ImGui::BeginDisabled(!ready.ready() || m.analysis_stale());
    if (ImGui::Button(T("Approve and create archive"))) {
        ui.focus_create = true;
        if (ready.output_exists)
            ui.confirm_overwrite_archive = true;
        else
            m.start_create(false);
    }
    ImGui::EndDisabled();
    if (!ready.ready()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", ready.problems.front().c_str());
    }
    ImGui::End();
}

void profiles_panel(Model& m, UiState& ui, Platform& platform) {
    if (ui.focus_profiles) {
        ImGui::SetNextWindowFocus();
        ui.focus_profiles = false;
    }
    if (!ImGui::Begin(T("Profiles"))) {
        ImGui::End();
        return;
    }
    if (ui.profile_selected.empty() || !m.find_profile(ui.profile_selected))
        ui.profile_selected = m.profile_name();
    if (ImGui::BeginTable("profiles", 3,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_SizingFixedFit,
                          ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 9))) {
        ImGui::TableSetupColumn(T("Name"));
        ImGui::TableSetupColumn(T("Kind"));
        ImGui::TableSetupColumn(T("Description"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        for (const auto& p : m.profiles()) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const std::string label = p.name + (p.name == m.profile_name() ? "  *" : "");
            if (ImGui::Selectable(label.c_str(), p.name == ui.profile_selected,
                                  ImGuiSelectableFlags_SpanAllColumns))
                ui.profile_selected = p.name;
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(p.builtin ? T("built-in") : T("user"));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(p.description.c_str());
        }
        ImGui::EndTable();
    }
    ImGui::TextDisabled(
        "%s", T("* used for new jobs (working settings in Create, Algorithms, Resources, and Planner)"));
    const config::Profile* sel = m.find_profile(ui.profile_selected);
    const bool user = sel && !sel->builtin;
    auto report = [&m](const Status& s) {
        if (!s)
            m.message(Level::error, s.error().message);
    };
    if (ImGui::Button(T("Use for new jobs")) && sel)
        m.select_profile(sel->name);
    ImGui::SameLine();
    if (ImGui::Button(T("Save working settings as..."))) {
        ui.name_action = 1;
        ui.name_buf[0] = ui.desc_buf[0] = 0;
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!(user && sel->name == m.profile_name()));
    if (ImGui::Button(T("Save working settings")) && sel)
        report(m.save_profile_as(sel->name, sel->description, true));
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!m.codecs_modified() && !m.tuning_modified() && m.codec.empty());
    if (ImGui::Button(T("Reset working settings")))
        m.reset_working();
    ImGui::EndDisabled();
    if (ImGui::Button(T("Duplicate...")) && sel) {
        ui.name_action = 2;
        (void)std::snprintf(ui.name_buf, sizeof ui.name_buf, "%s copy", sel->name.c_str());
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!user);
    if (ImGui::Button(T("Rename...")) && sel) {
        ui.name_action = 3;
        (void)std::snprintf(ui.name_buf, sizeof ui.name_buf, "%s", sel->name.c_str());
    }
    ImGui::SameLine();
    if (ImGui::Button(T("Delete...")))
        ui.confirm_delete_profile = true;
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(T("Import...")))
        platform.open_profile([&m](const auto& p) {
            if (!p.empty())
                // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
                m.post([p](Model& mm) {
                    if (auto s = mm.import_profile(p.front()); !s)
                        mm.message(Level::error, "import: " + s.error().message);
                });
        });
    ImGui::SameLine();
    if (ImGui::Button(T("Export...")) && sel)
        platform.save_profile(
            [&m, name = sel->name](const auto& p) {
                if (!p.empty())
                    // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
                    m.post([p, name](Model& mm) {
                        if (auto s = mm.export_profile(name, p.front()); !s)
                            mm.message(Level::error, "export: " + s.error().message);
                        else
                            mm.message(Level::info,
                                       "Exported '" + name + "' to " + utf8_from_path(p.front()));
                    });
            },
            path_from_utf8((ui.profile_selected + ".json").c_str()));

    static const char* titles[] = {"", "Save working settings as", "Duplicate profile", "Rename profile"};
    if (ui.name_action)
        ImGui::OpenPopup(T("Profile name"));
    if (ImGui::BeginPopupModal(T("Profile name"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(T(titles[ui.name_action]));
        ImGui::InputText(T("Name"), ui.name_buf, sizeof ui.name_buf);
        if (ui.name_action == 1)
            ImGui::InputText(T("Description"), ui.desc_buf, sizeof ui.desc_buf);
        if (ImGui::Button(T("OK"))) {
            Status s;
            if (ui.name_action == 1)
                s = m.save_profile_as(ui.name_buf, ui.desc_buf, false);
            else if (ui.name_action == 2 && sel)
                s = m.duplicate_profile(sel->name, ui.name_buf);
            else if (ui.name_action == 3 && sel)
                s = m.rename_profile(sel->name, ui.name_buf);
            report(s);
            if (s)
                ui.profile_selected = ui.name_buf;
            ui.name_action = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(T("Cancel"))) {
            ui.name_action = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (ui.confirm_delete_profile) {
        ImGui::OpenPopup(T("Delete profile?"));
        ui.confirm_delete_profile = false;
    }
    if (ImGui::BeginPopupModal(T("Delete profile?"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("%s '%s'?", T("Delete the profile file of"), ui.profile_selected.c_str());
        if (ImGui::Button(T("Delete"))) {
            report(m.delete_profile(ui.profile_selected));
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(T("Cancel")))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    if (sel) {
        ImGui::SeparatorText(T("Validation"));
        const auto issues = config::validate_profile(*sel);
        if (issues.empty())
            ImGui::TextUnformatted(T("Valid for this build."));
        issue_lines(issues);
        ImGui::SeparatorText(T("Compare"));
        if (ImGui::BeginCombo(T("Compare with"), ui.compare_with.c_str())) {
            for (const auto& p : m.profiles())
                if (p.name != sel->name && ImGui::Selectable(p.name.c_str(), p.name == ui.compare_with))
                    ui.compare_with = p.name;
            ImGui::EndCombo();
        }
        if (const config::Profile* other = m.find_profile(ui.compare_with); other && other != sel) {
            const auto diff = config::diff_profiles(*sel, *other);
            ImGui::Text("%zu %s", diff.size(), T("differences"));
            if (ImGui::BeginTable("diff", 3,
                                  ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                                  ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 12))) {
                ImGui::TableSetupColumn(T("Setting"));
                ImGui::TableSetupColumn(sel->name.c_str());
                ImGui::TableSetupColumn(other->name.c_str());
                ImGui::TableHeadersRow();
                for (const auto& d : diff) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(d.path.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(d.a.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(d.b.c_str());
                }
                ImGui::EndTable();
            }
        }
    }
    ImGui::End();
}

void selftest_window(Model& m, UiState& ui) {
    if (!ui.show_selftest)
        return;
    if (!ImGui::Begin(T("Self-test"), &ui.show_selftest)) {
        ImGui::End();
        return;
    }
    ImGui::TextWrapped("%s",
                       T("Known-answer and round-trip checks of every compiled codec, filter, and "
                         "transformation, the integrity hashes, and a small archive, on this machine."));
    if (ImGui::Button(T("Run self-test")))
        m.start_selftest();
    progress_panel(m, JobKind::selftest);
    if (const auto& r = m.last_selftest()) {
        ImGui::Text("%zu %s, %zu %s, %zu %s, %.2f s", r->passed, T("passed"), r->failed, T("failed"),
                    r->skipped, T("skipped"), r->seconds);
        if (ImGui::BeginTable("checks", 3,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn(T("Result"));
            ImGui::TableSetupColumn(T("Check"));
            ImGui::TableSetupColumn(T("Detail"), ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();
            for (const auto& c : r->checks) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                const ImVec4 col = c.skipped ? col_muted() : c.passed ? col_success() : col_error();
                ImGui::TextColored(col, "%s",
                                   c.skipped  ? T("skipped")
                                   : c.passed ? T("passed")
                                              : T("FAILED"));
                ImGui::TableNextColumn();
                ImGui::Text("%s: %s", c.group.c_str(), c.name.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(c.detail.c_str());
            }
            ImGui::EndTable();
        }
    }
    ImGui::End();
}

// Job queue manager: queue with priorities and a concurrency
// limit, history with saved reports, retry, resume, export.
// Real-time operation monitor: charts over the last samples
// and the statistics of a running job, or of the job that finished last.
constexpr double kMiB = 1024.0 * 1024.0;

// A time-series plot of the monitor's samples, newest at x = 0.
struct Series {
    const char* label;
    std::vector<double> ys;
};
void time_plot(const char* title, const char* unit, const std::vector<double>& xs,
               const std::vector<Series>& series, double limit = 0, const char* limit_label = nullptr) {
    if (!ImPlot::BeginPlot(title, ImVec2(-1, ImGui::GetFontSize() * 9), ImPlotFlags_NoMouseText))
        return;
    ImPlot::SetupAxes(T("seconds"), unit, 0, ImPlotAxisFlags_AutoFit | ImPlotAxisFlags_RangeFit);
    const double span = xs.empty() ? 60.0 : std::max(10.0, -xs.front());
    ImPlot::SetupAxisLimits(ImAxis_X1, -span, 0, ImPlotCond_Always);
    ImPlot::SetupAxisLimitsConstraints(ImAxis_Y1, 0, HUGE_VAL);
    ImPlot::SetupLegend(ImPlotLocation_NorthWest);
    for (const auto& s : series)
        if (!xs.empty())
            ImPlot::PlotLine(s.label, xs.data(), s.ys.data(), static_cast<int>(xs.size()));
    if (limit > 0 && limit_label)
        ImPlot::PlotInfLines(limit_label, &limit, 1,
                             ImPlotSpec(ImPlotProp_Flags, ImPlotInfLinesFlags_Horizontal));
    ImPlot::EndPlot();
}

// Horizontal bars, largest first, at most `max_bars`.
void bar_plot(const char* title, const char* unit, std::vector<std::pair<std::string, double>> bars,
              std::size_t max_bars = 12) {
    std::sort(bars.begin(), bars.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    if (bars.size() > max_bars)
        bars.resize(max_bars);
    if (bars.empty()) {
        ImGui::TextDisabled("%s: %s", title, T("nothing yet"));
        return;
    }
    // Top to bottom in descending order.
    std::reverse(bars.begin(), bars.end());
    std::vector<double> values, positions;
    std::vector<const char*> labels;
    for (std::size_t i = 0; i < bars.size(); ++i) {
        values.push_back(bars[i].second);
        positions.push_back(static_cast<double>(i));
        labels.push_back(bars[i].first.c_str());
    }
    const float height = ImGui::GetFontSize() * (3.5f + 1.6f * static_cast<float>(bars.size()));
    if (!ImPlot::BeginPlot(title, ImVec2(-1, height), ImPlotFlags_NoMouseText | ImPlotFlags_NoLegend))
        return;
    ImPlot::SetupAxes(unit, nullptr, ImPlotAxisFlags_AutoFit, ImPlotAxisFlags_AutoFit);
    ImPlot::SetupAxisTicks(ImAxis_Y1, positions.data(), static_cast<int>(positions.size()), labels.data());
    ImPlot::PlotBars(title, values.data(), static_cast<int>(values.size()), 0.6, 0,
                     ImPlotSpec(ImPlotProp_Flags, ImPlotBarsFlags_Horizontal));
    ImPlot::EndPlot();
}

// Algorithm comparison (D-0042): candidates run through real
// creation and extraction on identical input; results in a sortable,
// filterable table with charts and CSV/JSON export.
void bench_panel(Model& m, UiState& ui, Platform& platform) {
    if (ui.focus_bench) {
        ImGui::SetNextWindowFocus();
        ui.focus_bench = false;
    }
    if (!ImGui::Begin(T("Benchmark"))) {
        ImGui::End();
        return;
    }
    auto& b = m.bench;
    ImGui::SeparatorText(T("Input"));
    if (b.inputs.empty()) {
        ImGui::TextWrapped("%s", m.inputs().empty()
                                     ? T("No input: add files or folders here or in Create archive.")
                                     : T("The inputs of Create archive are used."));
    } else {
        std::size_t remove = b.inputs.size();
        for (std::size_t i = 0; i < b.inputs.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::SmallButton(T("Remove")))
                remove = i;
            ImGui::SameLine();
            ImGui::TextUnformatted(utf8_from_path(b.inputs[i]).c_str());
            ImGui::PopID();
        }
        if (remove < b.inputs.size())
            b.inputs.erase(b.inputs.begin() + static_cast<std::ptrdiff_t>(remove));
    }
    auto add_paths = [&m](const std::vector<std::filesystem::path>& p) {
        // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
        m.post([p](Model& mm) {
            for (const auto& x : p)
                if (std::find(mm.bench.inputs.begin(), mm.bench.inputs.end(), x) == mm.bench.inputs.end())
                    mm.bench.inputs.push_back(x);
        });
    };
    if (ImGui::Button(T("Add file...")))
        platform.open_files(add_paths, false);
    ImGui::SameLine();
    if (ImGui::Button(T("Add folder...")))
        platform.open_folders(add_paths);
    ImGui::SameLine();
    ImGui::BeginDisabled(b.inputs.empty());
    if (ImGui::Button(T("Use the archive inputs")))
        b.inputs.clear();
    ImGui::EndDisabled();

    ImGui::SeparatorText(T("Candidates"));
    ImGui::TextWrapped(
        T("Codecs run alone on the blocks of the working profile (%s), with filters, stream transforms, "
          "deduplication, dictionaries, and delta coding off, so every codec compresses the same data."),
        m.profile_name().c_str());
    static const std::vector<std::string> keys = [] {
        std::vector<std::string> v;
        for (const auto& e : Registry::instance().methods())
            if (e.block && e.info.kind == MethodKind::codec && e.availability == Availability::available)
                v.emplace_back(e.info.key);
        return v;
    }();
    ui.bench_codec = std::clamp(ui.bench_codec, 0, static_cast<int>(keys.size()) - 1);
    const MethodEntry* ce = Registry::instance().find(keys[static_cast<std::size_t>(ui.bench_codec)]);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
    if (ImGui::BeginCombo("##benchcodec", keys[static_cast<std::size_t>(ui.bench_codec)].c_str())) {
        for (int i = 0; i < static_cast<int>(keys.size()); ++i)
            if (ImGui::Selectable(keys[static_cast<std::size_t>(i)].c_str(), i == ui.bench_codec)) {
                ui.bench_codec = i;
                ui.bench_level_set = false;
            }
        ImGui::EndCombo();
    }
    std::string spec = ce ? std::string(ce->info.key) : std::string();
    if (ce && !ce->info.params.empty()) {
        const ParamSpec& ps = ce->info.params.front();
        if (!ui.bench_level_set)
            ui.bench_level = static_cast<int>(ps.def);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        if (ImGui::SliderInt(std::string(ps.key).c_str(), &ui.bench_level, static_cast<int>(ps.min),
                             static_cast<int>(ps.max), "%d", ImGuiSliderFlags_AlwaysClamp))
            ui.bench_level_set = true;
        if (ui.bench_level_set)
            spec += std::format(":{}={}", ps.key, ui.bench_level);
    }
    ImGui::SameLine();
    const bool listed = std::find(b.codecs.begin(), b.codecs.end(), spec) != b.codecs.end();
    ImGui::BeginDisabled(listed);
    if (ImGui::Button(T("Add codec")))
        b.codecs.push_back(spec);
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(T("All codecs"))) {
        for (const auto& k : keys)
            if (std::find(b.codecs.begin(), b.codecs.end(), k) == b.codecs.end())
                b.codecs.push_back(k);
    }
    if (!b.codecs.empty()) {
        std::size_t remove = b.codecs.size();
        for (std::size_t i = 0; i < b.codecs.size(); ++i) {
            ImGui::PushID(static_cast<int>(1000 + i));
            if (ImGui::SmallButton("x"))
                remove = i;
            ImGui::SameLine();
            ImGui::TextUnformatted(b.codecs[i].c_str());
            ImGui::PopID();
            if ((i + 1) % 6)
                ImGui::SameLine(0, ImGui::GetFontSize());
        }
        ImGui::NewLine();
        if (remove < b.codecs.size())
            b.codecs.erase(b.codecs.begin() + static_cast<std::ptrdiff_t>(remove));
        if (ImGui::SmallButton(T("Clear codecs")))
            b.codecs.clear();
    }
    if (ImGui::TreeNode(T("Complete profiles"))) {
        for (const auto& p : m.profiles()) {
            bool on = std::find(b.profiles.begin(), b.profiles.end(), p.name) != b.profiles.end();
            if (ImGui::Checkbox(p.name.c_str(), &on)) {
                if (on)
                    b.profiles.push_back(p.name);
                else
                    std::erase(b.profiles, p.name);
            }
        }
        ImGui::TreePop();
    }
    if (ImGui::TreeNode(T("Ablation: the working profile without one feature"))) {
        for (auto f : engine::kAblationFeatures) {
            const std::string name(f);
            bool on = std::find(b.ablate.begin(), b.ablate.end(), name) != b.ablate.end();
            if (ImGui::Checkbox(name.c_str(), &on)) {
                if (on)
                    b.ablate.push_back(name);
                else
                    std::erase(b.ablate, name);
            }
        }
        help_marker(
            T("The working profile runs as the reference, then once with each chosen feature turned off. "
              "A feature it already has off is noted and not run."));
        ImGui::TreePop();
    }
    int reps = static_cast<int>(b.repetitions);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
    if (ImGui::SliderInt(T("Runs per candidate"), &reps, 1, static_cast<int>(engine::kMaxBenchRepetitions),
                         "%d", ImGuiSliderFlags_AlwaysClamp))
        b.repetitions = static_cast<std::uint32_t>(reps);
    ImGui::SameLine();
    ImGui::Checkbox(T("Reproducible archives"), &b.deterministic);
    help_marker(
        T("Archives get a derived identifier so their sizes repeat exactly; time budgets and candidate "
          "deadlines then do not limit the work."));
    std::vector<std::string> notes;
    const auto cands = m.bench_candidates(&notes);
    if (!cands)
        ImGui::TextColored(col_error(), "%s", cands.error().message.c_str());
    const bool has_input = !b.inputs.empty() || !m.inputs().empty();
    ImGui::BeginDisabled(!cands || cands->empty() || !has_input);
    if (ImGui::Button(T("Run benchmark")))
        m.start_bench();
    ImGui::EndDisabled();
    if (cands) {
        ImGui::SameLine();
        ImGui::TextDisabled(T("%zu candidate(s), %u run(s) each"), cands->size(), b.repetitions);
    }
    for (const auto& n : notes)
        ImGui::TextDisabled("%s", n.c_str());
    progress_panel(m, JobKind::bench);

    const auto& r = m.last_bench();
    if (!r) {
        ImGui::End();
        return;
    }
    ImGui::SeparatorText(T("Results"));
    ImGui::Text(T("%llu files, %s, %u run(s) per candidate, %.1f s"),
                static_cast<unsigned long long>(r->files), format_bytes(r->input_bytes).c_str(),
                r->repetitions, r->seconds);
    if (ImGui::TreeNode(T("Environment"))) {
        const auto& sys = r->environment.system;
        ImGui::BulletText("%s, %u %s, %s", sys.processor.c_str(), sys.logical_processors,
                          T("logical processors"), format_bytes(sys.memory_bytes).c_str());
        ImGui::BulletText("%s", sys.os.c_str());
        std::string features;
        for (const auto& f : sys.cpu_features)
            features += (features.empty() ? "" : " ") + f;
        ImGui::BulletText("%s: %s", T("Processor features"), features.empty() ? "-" : features.c_str());
        ImGui::BulletText("%s", r->environment.build.c_str());
        for (const auto& l : r->environment.libraries)
            ImGui::BulletText("%s", l.c_str());
        ImGui::TreePop();
    }
    for (const auto& n : r->notes)
        ImGui::TextDisabled("%s", n.c_str());
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
    ImGui::InputTextWithHint("##benchfilter", T("filter candidates"), ui.bench_filter,
                             sizeof ui.bench_filter);
    const char* kind_names[] = {T("codecs"), T("profiles"), T("ablation")};
    for (int k = 0; k < 3; ++k) {
        ImGui::SameLine();
        ImGui::Checkbox(kind_names[k], &ui.bench_kinds[k]);
    }
    ImGui::SameLine();
    if (ImGui::Button(T("Export..."))) {
        platform.save_table(
            [&m](const auto& p) {
                if (!p.empty())
                    // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
                    m.post([p](Model& mm) {
                        if (auto s = mm.export_bench(p.front()); !s)
                            mm.message(Level::error, s.error().message);
                        else
                            mm.message(Level::info,
                                       "Benchmark results written to " + utf8_from_path(p.front()));
                    });
            },
            "benchmark.csv");
    }
    unsigned kinds = 0;
    for (int k = 0; k < 3; ++k)
        if (ui.bench_kinds[k])
            kinds |= 1u << k;
    const auto rows = bench_rows(*r, ui.bench_filter, kinds, static_cast<BenchColumn>(ui.bench_sort_column),
                                 ui.bench_sort_ascending);
    constexpr ImGuiTableFlags flags =
        ImGuiTableFlags_Sortable | ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollX |
        ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingFixedFit;
    const float table_h = ImGui::GetTextLineHeightWithSpacing() *
                          (2.5f + static_cast<float>(std::min<std::size_t>(rows.size(), 12)));
    if (ImGui::BeginTable("bench", 12, flags, ImVec2(0, table_h))) {
        ImGui::TableSetupScrollFreeze(1, 1);
        ImGui::TableSetupColumn(T("Candidate"), ImGuiTableColumnFlags_NoHide, 0,
                                static_cast<ImGuiID>(BenchColumn::candidate));
        ImGui::TableSetupColumn(T("Kind"), 0, 0, static_cast<ImGuiID>(BenchColumn::kind));
        ImGui::TableSetupColumn(T("Archive"), ImGuiTableColumnFlags_DefaultSort, 0,
                                static_cast<ImGuiID>(BenchColumn::archive));
        ImGui::TableSetupColumn(T("Ratio"), 0, 0, static_cast<ImGuiID>(BenchColumn::ratio));
        ImGui::TableSetupColumn(T("Overhead"), 0, 0, static_cast<ImGuiID>(BenchColumn::overhead));
        ImGui::TableSetupColumn(T("Compress s (sd)"), 0, 0, static_cast<ImGuiID>(BenchColumn::compress));
        ImGui::TableSetupColumn(T("MiB/s"), 0, 0, static_cast<ImGuiID>(BenchColumn::compress_speed));
        ImGui::TableSetupColumn(T("Extract s (sd)"), 0, 0, static_cast<ImGuiID>(BenchColumn::extract));
        ImGui::TableSetupColumn(T("MiB/s##x"), 0, 0, static_cast<ImGuiID>(BenchColumn::extract_speed));
        ImGui::TableSetupColumn(T("Memory"), 0, 0, static_cast<ImGuiID>(BenchColumn::memory));
        ImGui::TableSetupColumn(T("CPU"), 0, 0, static_cast<ImGuiID>(BenchColumn::cpu));
        ImGui::TableSetupColumn(T("Round trip"), ImGuiTableColumnFlags_NoSort);
        ImGui::TableHeadersRow();
        if (ImGuiTableSortSpecs* sort = ImGui::TableGetSortSpecs(); sort && sort->SpecsDirty) {
            if (sort->SpecsCount > 0) {
                ui.bench_sort_column = static_cast<int>(sort->Specs[0].ColumnUserID);
                ui.bench_sort_ascending = sort->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
            }
            sort->SpecsDirty = false;
        }
        for (const std::size_t i : rows) {
            const auto& x = r->results[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(x.label.c_str());
            if (ImGui::IsItemHovered() && !x.methods.empty()) {
                std::string tip;
                for (const auto& mth : x.methods)
                    tip += mth + "\n";
                ImGui::SetTooltip("%s", tip.c_str());
            }
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(std::string(engine::bench_kind_name(x.kind)).c_str());
            if (!x.error.empty()) {
                ImGui::TableSetColumnIndex(11);
                ImGui::TextColored(col_warning(), "%s: %s", T("not run"), x.error.c_str());
                continue;
            }
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(format_bytes(static_cast<std::uint64_t>(x.archive_bytes.mean)).c_str());
            if (x.archive_bytes.min != x.archive_bytes.max && ImGui::IsItemHovered())
                ImGui::SetTooltip(T("%.0f to %.0f bytes over the runs"), x.archive_bytes.min,
                                  x.archive_bytes.max);
            ImGui::TableNextColumn();
            ImGui::Text("%.2f%%", x.ratio * 100.0);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(format_bytes(x.overhead_bytes).c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%.4f (%.4f)", x.compress_seconds.mean, x.compress_seconds.stddev);
            ImGui::TableNextColumn();
            ImGui::Text("%.1f", x.compress_mib_s);
            ImGui::TableNextColumn();
            ImGui::Text("%.4f (%.4f)", x.extract_seconds.mean, x.extract_seconds.stddev);
            ImGui::TableNextColumn();
            ImGui::Text("%.1f", x.extract_mib_s);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(
                format_bytes(static_cast<std::uint64_t>(bench_value(x, BenchColumn::memory))).c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%.0f%%", x.cpu_percent.mean);
            ImGui::TableNextColumn();
            if (x.round_trip_ok)
                ImGui::TextColored(col_success(), T("verified (%llu files)"),
                                   static_cast<unsigned long long>(x.compared_files));
            else
                ImGui::TextColored(col_error(), "%s: %s", T("FAILED"), x.round_trip_note.c_str());
        }
        ImGui::EndTable();
    }
    const char* charts[] = {T("Archive size"), T("Compression time"), T("Extraction time"), T("Peak memory"),
                            T("Ratio and compression speed")};
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
    ImGui::Combo(T("Chart"), &ui.bench_chart, charts, 5);
    if (ui.bench_chart < 4) {
        const BenchColumn col[] = {BenchColumn::archive, BenchColumn::compress, BenchColumn::extract,
                                   BenchColumn::memory};
        const char* units[] = {T("bytes"), T("seconds"), T("seconds"), T("bytes")};
        std::vector<std::pair<std::string, double>> bars;
        for (const std::size_t i : rows)
            if (r->results[i].error.empty())
                bars.emplace_back(r->results[i].label, bench_value(r->results[i], col[ui.bench_chart]));
        bar_plot(charts[ui.bench_chart], units[ui.bench_chart], std::move(bars), 24);
    } else if (ImPlot::BeginPlot(charts[4], ImVec2(-1, ImGui::GetFontSize() * 18), ImPlotFlags_NoMouseText)) {
        ImPlot::SetupAxes(T("compression MiB/s"), T("archive / input (%)"), ImPlotAxisFlags_AutoFit,
                          ImPlotAxisFlags_AutoFit);
        for (const std::size_t i : rows) {
            const auto& x = r->results[i];
            if (!x.error.empty())
                continue;
            const double xs = x.compress_mib_s, ys = x.ratio * 100.0;
            ImPlot::PlotScatter(x.label.c_str(), &xs, &ys, 1);
        }
        ImPlot::EndPlot();
    }
    ImGui::End();
}

void monitor_panel(Model& m, UiState& ui) {
    if (ui.focus_monitor) {
        ImGui::SetNextWindowFocus();
        ui.focus_monitor = false;
    }
    if (!ImGui::Begin(T("Monitor"))) {
        ImGui::End();
        return;
    }
    // Job selection: the first running job unless one is chosen.
    const auto active = m.jobs();
    std::vector<const JobInfo*> running;
    for (const auto& j : active)
        if (j.state == JobState::running && j.kind != JobKind::open_archive)
            running.push_back(&j);
    if (ui.monitor_job &&
        std::none_of(running.begin(), running.end(), [&](auto* j) { return j->id == ui.monitor_job; }))
        ui.monitor_job = 0;
    const auto stats = m.job_statistics(ui.monitor_job);
    std::string current =
        stats ? std::format("#{} {}", stats->id, stats->title) : std::string(T("no job yet"));
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 24);
    if (ImGui::BeginCombo(T("Job"), current.c_str())) {
        if (ImGui::Selectable(T("Automatic: first running job, else the last finished"), ui.monitor_job == 0))
            ui.monitor_job = 0;
        for (const auto* j : running) {
            const std::string label = std::format("#{} {}", j->id, j->title);
            if (ImGui::Selectable(label.c_str(), ui.monitor_job == j->id))
                ui.monitor_job = j->id;
        }
        ImGui::EndCombo();
    }
    // Controls: pause, resume, and cancel a running job; retry a finished one.
    if (stats && stats->running) {
        const JobStatus s = m.job_status(stats->id);
        ImGui::SameLine();
        if (s.pause_requested ? ImGui::Button(T("Resume")) : ImGui::Button(T("Pause")))
            m.pause_job(s.id, !s.pause_requested);
        ImGui::SameLine();
        if (ImGui::Button(T("Cancel")))
            m.cancel_job(s.id);
        help_marker(
            T("Pause holds the job at its next safe point: between files, blocks, or buffers. Blocks already "
              "being compressed finish first. Time paused counts toward a profile's time budget. Cancel "
              "works while paused and removes partial output."));
        const char* state = s.paused            ? T("paused")
                            : s.pause_requested ? T("pausing...")
                                                : engine::job_phase_name(s.phase);
        ImGui::Text("%s  %s %s  %s %s / %s", state, T("elapsed"), format_duration(s.elapsed).c_str(),
                    T("processed"), format_bytes(s.done_bytes).c_str(), format_bytes(s.total_bytes).c_str());
    } else if (stats) {
        const auto& hist = m.history();
        const auto h =
            std::find_if(hist.begin(), hist.end(), [&](const JobInfo& i) { return i.id == stats->id; });
        ImGui::SameLine();
        ImGui::BeginDisabled(h == hist.end() || !h->retryable);
        if (ImGui::Button(T("Retry")))
            m.retry_job(stats->id);
        ImGui::EndDisabled();
        if (h != hist.end())
            ImGui::Text("%s: %s", job_state_name(h->state), h->summary.c_str());
    }

    // Time series.
    const auto& samples = m.monitor();
    std::vector<double> xs;
    Series comp{T("compression"), {}}, decomp{T("decompression"), {}}, cpu{T("CPU"), {}};
    Series resident{T("process"), {}}, engine_mem{T("engine buffers"), {}}, output{T("archive output"), {}},
        temp{T("temporary files"), {}};
    double temp_limit = 0;
    const double now = samples.empty() ? 0 : samples.back().t;
    for (const auto& s : samples) {
        xs.push_back(s.t - now);
        comp.ys.push_back(s.compress_bps / kMiB);
        decomp.ys.push_back(s.decompress_bps / kMiB);
        cpu.ys.push_back(s.cpu_percent);
        resident.ys.push_back(static_cast<double>(s.resident_bytes) / kMiB);
        engine_mem.ys.push_back(static_cast<double>(s.engine_bytes) / kMiB);
        output.ys.push_back(static_cast<double>(s.output_bytes) / kMiB);
        temp.ys.push_back(static_cast<double>(s.temp_bytes) / kMiB);
        temp_limit = static_cast<double>(s.temp_limit) / kMiB;
    }
    if (ImGui::BeginTable("charts", 2, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextColumn();
        time_plot(T("Throughput"), "MiB/s", xs, {comp, decomp});
        ImGui::TableNextColumn();
        time_plot(T("CPU use"), "%", xs, {cpu});
        ImGui::TableNextColumn();
        time_plot(T("Memory"), "MiB", xs, {resident, engine_mem});
        ImGui::TableNextColumn();
        time_plot(T("Archive output and temporary storage"), "MiB", xs, {output, temp}, temp_limit,
                  T("temporary storage limit"));
        ImGui::EndTable();
    }

    if (!stats) {
        ImGui::TextDisabled("%s", T("Statistics appear when a job runs."));
        ImGui::End();
        return;
    }
    const engine::LiveStats& st = stats->stats;
    ImGui::SeparatorText(stats->running ? T("Running job") : T("Last finished job"));

    // Candidate evaluation progress (creation).
    if (st.blocks_queued) {
        const float f = static_cast<float>(st.blocks_done) / static_cast<float>(st.blocks_queued);
        const std::string overlay =
            std::format("{} / {} {}", st.blocks_done, st.blocks_queued, T("blocks evaluated"));
        ImGui::ProgressBar(f, ImVec2(ImGui::GetFontSize() * 20, 0), overlay.c_str());
        ImGui::SameLine();
        ImGui::Text("%llu %s (%.1f %s)", static_cast<unsigned long long>(st.candidates),
                    T("candidate configurations"),
                    st.blocks_done ? static_cast<double>(st.candidates) / static_cast<double>(st.blocks_done)
                                   : 0.0,
                    T("per block"));
    }
    // Deduplication effectiveness.
    if (stats->kind == JobKind::create) {
        const double pct = stats->done_bytes ? 100.0 * static_cast<double>(st.duplicate_bytes) /
                                                   static_cast<double>(stats->done_bytes)
                                             : 0.0;
        ImGui::Text("%s: %s %s (%.1f%% %s %s); %llu %s, %llu %s", T("Deduplication"),
                    format_bytes(st.duplicate_bytes).c_str(), T("not stored again"), pct, T("of"),
                    format_bytes(stats->done_bytes).c_str(),
                    static_cast<unsigned long long>(st.duplicate_chunks), T("repeated chunks"),
                    static_cast<unsigned long long>(st.duplicate_streams), T("identical streams"));
        ImGui::ProgressBar(static_cast<float>(pct / 100.0), ImVec2(ImGui::GetFontSize() * 20, 0),
                           std::format("{:.1f}%", pct).c_str());
    }

    std::vector<std::pair<std::string, double>> stages(st.stage_seconds.begin(), st.stage_seconds.end());
    std::vector<std::pair<std::string, double>> methods;
    methods.reserve(st.methods.size());
    for (const auto& [k, n] : st.methods)
        methods.emplace_back(k, static_cast<double>(n));
    if (stats->kind != JobKind::create) {
        bar_plot(T("Time per stage"), T("seconds"), stages);
        ImGui::TextDisabled(
            "%s", T("Codec selection, candidate evaluation, deduplication, and savings per format are "
                    "measured while an archive is created."));
    } else {
        bar_plot(T("Time per stage"), T("seconds"), stages);
        bar_plot(T("Codec selection (blocks)"), T("blocks"), methods);
    }
    help_marker(
        T("Encoder and dictionary-training time is summed over the threads that ran it, so it can exceed the "
          "elapsed time."));

    // Per-format savings.
    if (!st.formats.empty()) {
        ImGui::SeparatorText(T("Savings per format"));
        ImGui::TextDisabled(
            "%s", T("Input stored in blocks, and the archive bytes of those blocks shared in proportion "
                    "to each format's bytes. Deduplicated bytes are counted above."));
        if (ImGui::BeginTable("formats", 4,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY,
                              ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 8))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn(T("Format"), ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn(T("Input"));
            ImGui::TableSetupColumn(T("Archive"));
            ImGui::TableSetupColumn(T("Saved"), ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 10);
            ImGui::TableHeadersRow();
            std::vector<std::pair<std::string, engine::LiveStats::Savings>> rows(st.formats.begin(),
                                                                                 st.formats.end());
            std::sort(rows.begin(), rows.end(),
                      [](const auto& a, const auto& b) { return a.second.in > b.second.in; });
            for (const auto& [f, sv] : rows) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(f.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(format_bytes(sv.in).c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(format_bytes(sv.out).c_str());
                ImGui::TableNextColumn();
                const double saved =
                    sv.in ? 1.0 - static_cast<double>(sv.out) / static_cast<double>(sv.in) : 0.0;
                ImGui::ProgressBar(static_cast<float>(std::max(0.0, saved)), ImVec2(-1, 0),
                                   std::format("{:.1f}%", saved * 100.0).c_str());
            }
            ImGui::EndTable();
        }
    }
    ImGui::End();
}

void jobs_panel(Model& m, UiState& ui, Platform& platform) {
    if (ui.focus_jobs) {
        ImGui::SetNextWindowFocus();
        ui.focus_jobs = false;
    }
    if (!ImGui::Begin(T("Jobs"))) {
        ImGui::End();
        return;
    }
    auto settings = m.settings();
    int limit = static_cast<int>(settings.queue.max_concurrent_jobs);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
    if (ImGui::SliderInt(T("Jobs at a time"), &limit, 1, 16, "%d", ImGuiSliderFlags_AlwaysClamp) &&
        limit != static_cast<int>(settings.queue.max_concurrent_jobs)) {
        settings.queue.max_concurrent_jobs = static_cast<std::uint32_t>(limit);
        m.update_settings(settings);
        m.pause_queue(m.queue_paused()); // starts waiting jobs when the limit rose
    }
    help_marker(
        T("Jobs beyond this number wait in the queue. Each running job uses the threads its profile allows. "
          "Opening an archive never waits."));
    ImGui::SameLine();
    bool cont = settings.queue.continue_on_error;
    if (ImGui::Checkbox(T("Continue after a failed job"), &cont)) {
        settings.queue.continue_on_error = cont;
        m.update_settings(settings);
    }
    ImGui::SameLine();
    bool background = settings.queue.background_priority;
    if (ImGui::Checkbox(T("Background priority"), &background)) {
        settings.queue.background_priority = background;
        m.update_settings(settings);
    }
    help_marker(
        T("Jobs run below normal priority so other programs stay responsive; this window keeps normal "
          "priority."));
    ImGui::SameLine();
    if (m.queue_paused() ? ImGui::Button(T("Resume queue")) : ImGui::Button(T("Pause queue")))
        m.pause_queue(!m.queue_paused());
    help_marker(T(
        "Pausing keeps queued jobs waiting; running jobs continue. Archive creation cannot be resumed after "
        "it is cancelled or the application closes: it starts again from the beginning."));
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
    ImGui::SliderInt(T("Priority of new jobs"), &m.next_priority, -10, 10, "%d",
                     ImGuiSliderFlags_AlwaysClamp);
    help_marker(T("Queued jobs with a higher priority start first; equal priorities start in queue order."));

    ImGui::SeparatorText(T("Queue"));
    const auto active = m.jobs();
    if (active.empty())
        ImGui::TextDisabled("%s", T("No queued or running jobs."));
    else if (ImGui::BeginTable("queue", 6,
                               ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                   ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn("#");
        ImGui::TableSetupColumn(T("Job"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(T("Profile"));
        ImGui::TableSetupColumn(T("Priority"));
        ImGui::TableSetupColumn(T("Progress"), ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 12);
        ImGui::TableSetupColumn("");
        ImGui::TableHeadersRow();
        for (const auto& j : active) {
            ImGui::PushID(static_cast<int>(j.id));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%llu", static_cast<unsigned long long>(j.id));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(j.title.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(j.profile.empty() ? "-" : j.profile.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%d", j.priority);
            if (j.state == JobState::queued) {
                ImGui::SameLine();
                if (ImGui::SmallButton("+"))
                    m.set_priority(j.id, j.priority + 1);
                ImGui::SameLine();
                if (ImGui::SmallButton("-"))
                    m.set_priority(j.id, j.priority - 1);
            }
            ImGui::TableNextColumn();
            const JobStatus s = m.job_status(j.id);
            if (j.state == JobState::running) {
                const std::string overlay = s.paused          ? std::string(T("paused"))
                                            : s.fraction >= 0 ? std::format("{:.0f}%", s.fraction * 100.0)
                                                              : std::string(engine::job_phase_name(s.phase));
                ImGui::ProgressBar(s.fraction >= 0 ? static_cast<float>(s.fraction)
                                                   : -1.0f * static_cast<float>(ImGui::GetTime()),
                                   ImVec2(-1, 0), overlay.c_str());
            } else {
                ImGui::TextDisabled("%s", m.queue_paused() ? T("waiting (paused)") : T("waiting"));
            }
            ImGui::TableNextColumn();
            if (j.state == JobState::running && j.kind != JobKind::open_archive) {
                if (s.pause_requested ? ImGui::SmallButton(T("Resume")) : ImGui::SmallButton(T("Pause")))
                    m.pause_job(j.id, !s.pause_requested);
                ImGui::SameLine();
            }
            if (ImGui::SmallButton(T("Cancel")))
                m.cancel_job(j.id);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    ImGui::SeparatorText(T("History"));
    const auto& hist = m.history();
    ImGui::Text("%zu %s", hist.size(), T("finished jobs (kept across sessions with their reports)"));
    ImGui::SameLine();
    ImGui::BeginDisabled(hist.empty());
    if (ImGui::SmallButton(T("Clear history")))
        ui.confirm_clear_history = true;
    ImGui::EndDisabled();
    if (ui.confirm_clear_history) {
        ImGui::OpenPopup(T("Clear job history?"));
        ui.confirm_clear_history = false;
    }
    if (ImGui::BeginPopupModal(T("Clear job history?"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(T("All saved job records and reports will be deleted."));
        if (ImGui::Button(T("Clear history"))) {
            m.clear_history();
            ui.job_selected = ui.report_loaded = 0;
            ui.report_text.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(T("Cancel")))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    const JobInfo* sel = nullptr;
    if (ImGui::BeginTable("history", 6,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_SizingFixedFit,
                          ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 8))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("#");
        ImGui::TableSetupColumn(T("Job"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(T("Result"));
        ImGui::TableSetupColumn(T("Finished"));
        ImGui::TableSetupColumn(T("Duration"));
        ImGui::TableSetupColumn(T("Profile"));
        ImGui::TableHeadersRow();
        for (auto it = hist.rbegin(); it != hist.rend(); ++it) {
            const JobInfo& h = *it;
            if (h.id == ui.job_selected)
                sel = &h;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const std::string id = std::to_string(h.id);
            if (ImGui::Selectable(id.c_str(), h.id == ui.job_selected, ImGuiSelectableFlags_SpanAllColumns))
                ui.job_selected = h.id;
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(h.title.c_str());
            ImGui::TableNextColumn();
            const ImVec4 c = h.state == JobState::done     ? col_success()
                             : h.state == JobState::failed ? col_error()
                                                           : col_warning();
            ImGui::TextColored(c, "%s", job_state_name(h.state));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(local_time(h.finished_at, "%Y-%m-%d %H:%M:%S").c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(h.started_at ? format_duration(h.seconds).c_str() : "-");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(h.profile.empty() ? "-" : h.profile.c_str());
        }
        ImGui::EndTable();
    }
    if (!sel) {
        ImGui::TextDisabled("%s", T("Select a finished job to see its result and report."));
        ImGui::End();
        return;
    }
    ImGui::TextWrapped("%s", sel->summary.c_str());
    ImGui::BeginDisabled(!sel->retryable);
    if (ImGui::Button(T("Retry")))
        m.retry_job(sel->id);
    ImGui::EndDisabled();
    if (!sel->retryable) {
        ImGui::SameLine();
        help_marker(T("Jobs from earlier sessions are kept as records; queue them again from their panel."));
    }
    if (sel->resumable) {
        ImGui::SameLine();
        if (ImGui::Button(T("Resume")))
            m.resume_job(sel->id);
        help_marker(T("Continues the extraction: files already restored are kept when their content matches, "
                      "everything else is written again."));
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!sel->has_report);
    if (ImGui::Button(T("Export report..."))) {
        const auto id = sel->id;
        platform.save_report(
            [&m, id](const auto& p) {
                if (p.empty())
                    return;
                // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
                m.post([p, id](Model& mm) {
                    if (auto s = mm.export_report(id, p.front()); !s)
                        mm.message(Level::error, s.error().message);
                    else
                        mm.message(Level::info, "Report written to " + utf8_from_path(p.front()));
                });
            },
            std::format("{}-{}.json", job_kind_name(sel->kind), sel->id));
    }
    ImGui::EndDisabled();
    if (sel->has_report) {
        if (ui.report_loaded != sel->id) {
            auto r = m.job_report(sel->id);
            ui.report_text = r ? std::move(*r) : r.error().message;
            ui.report_loaded = sel->id;
        }
        constexpr std::size_t kShown = 256 << 10;
        ImGui::BeginChild("report", ImVec2(0, 0), ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_HorizontalScrollbar);
        ImGui::TextUnformatted(ui.report_text.data(),
                               ui.report_text.data() + std::min(ui.report_text.size(), kShown));
        if (ui.report_text.size() > kShown)
            ImGui::TextDisabled("%s", T("(report truncated here; export it to see all of it)"));
        ImGui::EndChild();
    }
    ImGui::End();
}

// Log viewer: severity filters and search over the messages
// of this session; the diagnostic log files keep them across sessions
//.
void logging_level_combo(Model& m) {
    auto st = m.settings();
    const char* levels[] = {"debug", "info", "warning", "error"};
    int li = static_cast<int>(parse_level(st.logging.level).value_or(Level::info));
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
    if (ImGui::Combo(T("Logging level"), &li, levels, 4)) {
        st.logging.level = levels[li];
        m.update_settings(st);
    }
    help_marker(
        T("The least severe messages written to the diagnostic log files. The viewer shows every message of "
          "this session."));
}

void log_panel(Model& m, UiState& ui, Platform& platform) {
    if (!ui.show_log)
        return;
    if (!ImGui::Begin(T("Messages"), &ui.show_log)) {
        ImGui::End();
        return;
    }
    std::size_t counts[4] = {};
    for (const auto& msg : m.messages())
        ++counts[static_cast<int>(msg.level)];
    const char* names[] = {T("Debug"), T("Info"), T("Warnings"), T("Errors")};
    for (int l = 0; l < 4; ++l) {
        const std::string label = std::format("{} ({})##lvl{}", names[l], counts[l], l);
        ImGui::Checkbox(label.c_str(), &ui.log_show[l]);
        ImGui::SameLine();
    }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
    ImGui::InputTextWithHint("##logsearch", T("Search messages"), ui.log_search, sizeof(ui.log_search));
    ImGui::SameLine();
    if (ImGui::SmallButton(T("Clear")))
        m.clear_messages();
    ImGui::SameLine();
    std::vector<const Message*> shown;
    for (const auto& msg : m.messages())
        if (ui.log_show[static_cast<int>(msg.level)] && contains_nocase(msg.text, ui.log_search))
            shown.push_back(&msg);
    if (ImGui::SmallButton(T("Copy shown"))) {
        std::string all;
        for (const auto* msg : shown)
            all += local_time(std::chrono::system_clock::to_time_t(msg->when), "%Y-%m-%d %H:%M:%S") + " " +
                   level_name(msg->level) + " " + msg->text + "\n";
        ImGui::SetClipboardText(all.c_str());
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(T("Open log folder")))
        platform.reveal(m.log_dir());
    ImGui::SetItemTooltip("%s", utf8_from_path(m.log_file()).c_str());
    ImGui::SameLine();
    logging_level_combo(m);
    if (shown.size() != m.messages().size()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s",
                            std::format("{} / {} {}", shown.size(), m.messages().size(), T("shown")).c_str());
    }
    ImGui::BeginChild("msgs");
    ImGuiListClipper clip;
    clip.Begin(static_cast<int>(shown.size()));
    while (clip.Step())
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
            const Message& msg = *shown[static_cast<std::size_t>(i)];
            const ImVec4 c = msg.level == Level::error     ? col_error()
                             : msg.level == Level::warning ? col_warning()
                             : msg.level == Level::debug   ? ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)
                                                           : ImGui::GetStyleColorVec4(ImGuiCol_Text);
            const std::string t = local_time(std::chrono::system_clock::to_time_t(msg.when), "%H:%M:%S");
            ImGui::TextColored(c, "%s  %s", t.c_str(), msg.text.c_str());
        }
    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY())
        ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
    ImGui::End();
}

void about_window(UiState& ui) {
    if (!ui.show_about)
        return;
    if (!ImGui::Begin(T("About"), &ui.show_about, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }
    const AboutInfo about = about_info();
    ImGui::Text("%s %s", about.product.c_str(), about.version.c_str());
    ImGui::Text("%s: %s (%s)", T("License"), about.license.c_str(), about.repository.c_str());
    ImGui::Text("%s: %s %s, C++%d, %s, %s %s", T("Build"), build_info::compiler_id,
                build_info::compiler_version, build_info::cxx_standard,
                *build_info::build_type ? build_info::build_type : "-", build_info::distribution,
                T("distribution"));
    if (std::string_view(build_info::sanitizer) != "none")
        ImGui::Text("%s: %s", T("Sanitizer"), build_info::sanitizer);
    ImGui::Text(T("Archive format: up to %u.%u; reads archives that need a reader of version %u.0 to %u.%u"),
                archive::kFormatMajor, archive::kFormatMinor, archive::kFormatMajor, archive::kFormatMajor,
                archive::kFormatMinor);
    ImGui::Text("Dear ImGui %s, ImPlot %s", IMGUI_VERSION, IMPLOT_VERSION);
    static const sysinfo::SystemInfo sys = sysinfo::system_info();
    std::string features;
    for (const auto& f : sys.cpu_features)
        features += (features.empty() ? "" : " ") + f;
    ImGui::TextWrapped("%s: %s; %s", T("Processor"), sys.processor.c_str(),
                       features.empty() ? "-" : features.c_str());
    if (ImGui::TreeNode(T("Compiled methods"))) {
        for (const auto& e : Registry::instance().methods())
            ImGui::BulletText(
                "%s %s  [%s]  %s", std::string(e.info.key).c_str(),
                std::string(e.info.library_version).c_str(), std::string(e.info.license).c_str(),
                e.availability == Availability::available ? "" : std::string(e.unavailable_reason).c_str());
        ImGui::TreePop();
    }
    if (ImGui::TreeNode(T("Other capabilities"))) {
        for (const auto& c : Registry::instance().capabilities())
            if (c.kind != CapabilityKind::encoder && c.kind != CapabilityKind::decoder &&
                c.kind != CapabilityKind::precompressor && c.kind != CapabilityKind::transform)
                ImGui::BulletText("%s: %s %s%s", std::string(capability_kind_name(c.kind)).c_str(),
                                  std::string(c.name).c_str(), std::string(c.version).c_str(),
                                  c.available ? "" : T(" (not available)"));
        ImGui::TreePop();
    }
    ImGui::SeparatorText(T("Third-party notices"));
    const std::string_view text = notices::third_party_notices();
    ImGui::TextWrapped("%s",
                       T("This program is statically linked with the libraries below; their license texts "
                         "follow. The same text is in THIRD_PARTY_NOTICES.txt beside the executable."));
    if (ImGui::SmallButton(T("Copy notices")))
        ImGui::SetClipboardText(std::string(text).c_str());
    ImGui::BeginChild("notices", ImVec2(ImGui::GetFontSize() * 44, ImGui::GetFontSize() * 18),
                      ImGuiChildFlags_Borders);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    ImGui::End();
}

void settings_window(Model& m, UiState& ui, Platform& platform) {
    if (!ui.show_settings)
        return;
    if (!ImGui::Begin(T("Settings"), &ui.show_settings, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }
    config::Settings s = m.settings();
    bool changed = false;
    const char* themes[] = {"dark", "light", "high_contrast"};
    int ti =
        static_cast<int>(std::find(std::begin(themes), std::end(themes), s.gui.theme) - std::begin(themes));
    if (ti > 2)
        ti = 0;
    if (ImGui::Combo(T("Theme"), &ti, themes, 3)) {
        s.gui.theme = themes[ti];
        apply_theme(s.gui.theme);
        changed = true;
    }
    float scale = static_cast<float>(s.gui.font_scale);
    if (ImGui::SliderFloat(T("Text size"), &scale, 0.75f, 2.5f, "%.2fx", ImGuiSliderFlags_AlwaysClamp)) {
        s.gui.font_scale = scale;
        changed = true;
    }
    if (ImGui::BeginCombo(T("Default profile"), s.default_profile.c_str())) {
        for (const auto& p : m.profiles())
            if (ImGui::Selectable(p.name.c_str(), p.name == s.default_profile)) {
                s.default_profile = p.name;
                changed = true;
            }
        ImGui::EndCombo();
    }
    ImGui::SeparatorText(T("Default extraction options"));
    const char* overwrites[] = {"ask", "skip", "overwrite", "rename"};
    int oi =
        static_cast<int>(std::find(std::begin(overwrites), std::end(overwrites), s.extraction.overwrite) -
                         std::begin(overwrites));
    if (oi > 3)
        oi = 0;
    if (ImGui::Combo(T("Existing files"), &oi, overwrites, 4)) {
        s.extraction.overwrite = overwrites[oi];
        changed = true;
    }
    if (ImGui::Checkbox(T("Restore timestamps"), &s.extraction.restore_timestamps))
        changed = true;
    if (ImGui::Checkbox(T("Restore file attributes / permissions"), &s.extraction.restore_attributes))
        changed = true;
    if (ImGui::Checkbox(T("Restore security descriptors / ownership"), &s.extraction.restore_security))
        changed = true;
    if (ImGui::Checkbox(T("Restore alternate data streams"), &s.extraction.restore_alt_streams))
        changed = true;
    if (ImGui::Checkbox(T("Restore symbolic and hard links"), &s.extraction.restore_links))
        changed = true;
    ImGui::BeginDisabled(true);
    bool always_verify = true;
    ImGui::Checkbox(T("Verify every extracted file against BLAKE3 (always enforced)"), &always_verify);
    ImGui::EndDisabled();
    ImGui::SeparatorText(T("Resource ceilings"));
    ImGui::TextWrapped("%s", T("Limits for every job: a profile may use less, never more."));
    int ceiling_threads = static_cast<int>(s.resources.max_threads);
    if (ImGui::SliderInt(T("Threads##ceiling"), &ceiling_threads, 0,
                         static_cast<int>(std::max(1u, std::thread::hardware_concurrency())),
                         ceiling_threads == 0 ? T("no ceiling") : "%d", ImGuiSliderFlags_AlwaysClamp)) {
        s.resources.max_threads = static_cast<std::uint32_t>(ceiling_threads);
        changed = true;
    }
    if (mib_control(
            T("Memory##ceiling"), s.resources.max_memory_mib, 1u << 20, T("no ceiling"),
            T("Engine memory of a job (at least 64 MiB). A profile's automatic setting (2 GiB) is lowered to "
              "this when it is smaller."))) {
        if (s.resources.max_memory_mib && s.resources.max_memory_mib < 64)
            s.resources.max_memory_mib = 64;
        changed = true;
    }
    if (mib_control(T("Temporary disk usage##ceiling"), s.resources.max_temp_storage_mib, 1u << 24,
                    T("no ceiling"),
                    T("Largest temporary archive file a creation may write before it stops.")))
        changed = true;
    ImGui::SeparatorText(T("Temporary storage"));
    ImGui::TextWrapped("%s: %s", T("Work folder"),
                       s.temp_dir.empty() ? T("the system temporary folder") : s.temp_dir.c_str());
    if (ImGui::SmallButton(T("Choose..."))) {
        platform.open_folders([&m](const auto& p) {
            if (p.empty())
                return;
            // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
            m.post([p](Model& mm) {
                auto ns = mm.settings();
                ns.temp_dir = utf8_from_path(p.front());
                mm.update_settings(ns);
            });
        });
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(s.temp_dir.empty());
    if (ImGui::SmallButton(T("Use the system folder"))) {
        s.temp_dir.clear();
        changed = true;
    }
    ImGui::EndDisabled();
    help_marker(
        T("Holds work files without a destination of their own, such as the benchmark's archives and "
          "extractions. Archives and extracted files are always written under temporary names in their "
          "destination folder and renamed when complete."));
    ImGui::SeparatorText(T("Diagnostic log"));
    int kib = static_cast<int>(s.logging.max_file_kib);
    if (ImGui::InputInt(T("File size limit (KiB)"), &kib, 256, 1024)) {
        s.logging.max_file_kib = static_cast<std::uint32_t>(std::clamp(kib, 16, 65536));
        changed = true;
    }
    int files = static_cast<int>(s.logging.max_files);
    if (ImGui::SliderInt(T("Files kept"), &files, 1, 50, "%d", ImGuiSliderFlags_AlwaysClamp)) {
        s.logging.max_files = static_cast<std::uint32_t>(files);
        changed = true;
    }
    help_marker(
        T("When the log file reaches its size limit it is renamed with a number and a new one is started; "
          "the oldest beyond this count is deleted."));
    ImGui::SeparatorText(T("Notifications"));
    if (ImGui::Checkbox(T("Notify when a long job finishes or fails"), &s.gui.notifications))
        changed = true;
    ImGui::BeginDisabled(!s.gui.notifications);
    int after = static_cast<int>(s.gui.notify_after_seconds);
    if (ImGui::InputInt(T("Jobs running at least (seconds)"), &after, 5, 60)) {
        s.gui.notify_after_seconds = static_cast<std::uint32_t>(std::clamp(after, 0, 86400));
        changed = true;
    }
    ImGui::EndDisabled();
    help_marker(T(
        "A notice appears in the corner of the window, and the taskbar button flashes when the window is in "
        "the background. Cancelled jobs are not announced."));
    ImGui::SeparatorText(T("Exported reports"));
    if (ImGui::Checkbox(T("Include file and folder names"), &s.reports.include_file_names))
        changed = true;
    help_marker(
        T("When off, reports exported from the Jobs, Extract, and Benchmark panels show \"<name 1>\", "
          "\"<name 2>\", ... in place of each file or folder name, and \"<path>\" for other paths in "
          "messages. Reports kept with the job history are not changed."));
    if (changed)
        m.update_settings(s);
    logging_level_combo(m);
    ImGui::TextDisabled("%s: %s", T("Log file"), utf8_from_path(m.log_file()).c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton(T("Open log folder")))
        platform.reveal(m.log_dir());
    ImGui::TextDisabled("%s: %s", T("Configuration folder"), utf8_from_path(m.config_dir()).c_str());
    ImGui::End();
}

void append_unique_update_inputs(UiState& ui, const std::vector<std::filesystem::path>& paths) {
    for (const auto& p : paths) {
        if (std::find(ui.update_inputs.begin(), ui.update_inputs.end(), p) == ui.update_inputs.end())
            ui.update_inputs.push_back(p);
    }
}

void update_window(Model& m, UiState& ui, Platform& platform) {
    if (!ui.show_update)
        return;
    ImGui::SetNextWindowSize(ImVec2(640, 520), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(T("Update archive"), &ui.show_update)) {
        ImGui::End();
        return;
    }
    ImGui::TextWrapped("%s", T("Write a new archive from an existing one by keeping intact blocks and "
                               "encoding only added, changed, or overly dead blocks. Preview changes first, "
                               "then confirm."));

    ImGui::SeparatorText(T("Archive"));
    ImGui::TextWrapped("%s", ui.update_archive.empty() ? T("(none chosen)")
                                                       : utf8_from_path(ui.update_archive).c_str());
    if (ImGui::Button(T("Choose archive...")))
        pick_files_ui(m, ui, platform, true, [](Model& mm, UiState& u, const auto& p) {
            u.update_archive = p.front();
            mm.clear_update_preview();
        });

    ImGui::SeparatorText(T("Folders and files to update from"));
    if (ImGui::Button(T("Add folder...##upd")))
        pick_folders_ui(m, ui, platform, [](Model& mm, UiState& u, const auto& p) {
            append_unique_update_inputs(u, p);
            mm.clear_update_preview();
        });
    ImGui::SameLine();
    if (ImGui::Button(T("Add files...##upd")))
        pick_files_ui(m, ui, platform, false, [](Model& mm, UiState& u, const auto& p) {
            append_unique_update_inputs(u, p);
            mm.clear_update_preview();
        });
    ImGui::SameLine();
    ImGui::BeginDisabled(ui.update_inputs.empty());
    if (ImGui::Button(T("Clear##upd"))) {
        ui.update_inputs.clear();
        m.clear_update_preview();
    }
    ImGui::EndDisabled();

    if (ui.update_inputs.empty()) {
        ImGui::TextDisabled("%s", T("Add one or more folders or files to match against the archive."));
    } else {
        if (ImGui::BeginChild("##update-inputs", ImVec2(0, 90), ImGuiChildFlags_Borders)) {
            for (std::size_t i = 0; i < ui.update_inputs.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::SmallButton("X")) {
                    ui.update_inputs.erase(ui.update_inputs.begin() + static_cast<std::ptrdiff_t>(i));
                    m.clear_update_preview();
                    ImGui::PopID();
                    break;
                }
                ImGui::SameLine();
                ImGui::TextUnformatted(utf8_from_path(ui.update_inputs[i]).c_str());
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
    }

    ImGui::SeparatorText(T("Options"));
    if (ImGui::Checkbox(T("Compare file contents (--check-content)"), &ui.update_check_content))
        m.clear_update_preview();
    if (ImGui::Checkbox(T("Keep deleted files in the archive (--keep-deleted)"), &ui.update_keep_deleted))
        m.clear_update_preview();
    if (ImGui::Checkbox(T("Compress new content with the archive's own profile"), &ui.update_archive_profile))
        m.clear_update_preview();
    if (ui.update_archive_profile)
        ImGui::TextDisabled("%s", T("Archives made with changed settings or before version 0.7.0 name no "
                                    "profile and get Balanced."));
    else
        ImGui::TextDisabled("%s: %s", T("Profile for new blocks"), m.profile_name().c_str());

    const bool update_running = m.status(JobKind::update).kind == JobKind::update;
    const bool inputs_ready = !ui.update_archive.empty() && !ui.update_inputs.empty();
    ImGui::BeginDisabled(!inputs_ready || update_running);
    if (ImGui::Button(T("Preview changes"))) {
        m.clear_update_preview();
        m.start_update(ui.update_archive, ui.update_inputs, true, ui.update_check_content,
                       ui.update_keep_deleted, ui.update_archive_profile);
    }
    ImGui::EndDisabled();
    progress_panel(m, JobKind::update);

    const auto& prev = m.last_update_preview();
    const bool preview_matches =
        prev.has_value() && prev->archive == ui.update_archive && prev->inputs == ui.update_inputs &&
        prev->check_content == ui.update_check_content && prev->keep_deleted == ui.update_keep_deleted &&
        !prev->profile_key.empty() && prev->profile_key == m.update_profile_key(ui.update_archive_profile);
    if (preview_matches) {
        const auto& r = prev->report;
        ImGui::SeparatorText(T("Preview"));
        ImGui::Text("%s: %llu   %s: %llu   %s: %llu   %s: %llu   %s: %llu", T("Added"),
                    static_cast<unsigned long long>(r.added), T("Changed"),
                    static_cast<unsigned long long>(r.changed), T("Moved"),
                    static_cast<unsigned long long>(r.moved), T("Deleted"),
                    static_cast<unsigned long long>(r.deleted), T("Unchanged"),
                    static_cast<unsigned long long>(r.unchanged));
        ImGui::TextDisabled("%s: %s", T("Profile for new blocks"), r.profile.c_str());
        if (r.kept_deleted > 0)
            ImGui::TextDisabled("%s: %llu", T("Kept deleted"),
                                static_cast<unsigned long long>(r.kept_deleted));
        if (!r.untouched_roots.empty()) {
            std::string roots;
            for (std::size_t i = 0; i < r.untouched_roots.size(); ++i)
                roots += (i ? ", " : "") + r.untouched_roots[i];
            ImGui::TextDisabled("%s: %s", T("Untouched folders kept as-is"), roots.c_str());
        }
        if (r.rebuilt_fresh)
            ImGui::TextColored(
                col_warning(), "%s",
                T("More than half of content bytes need encoding; the archive will be rebuilt fresh."));
        if (r.deleted > 0 || r.changed > 0)
            ImGui::TextWrapped(
                "%s", T("Note: bytes of deleted or replaced files can remain inside kept blocks. Create a "
                        "fresh archive if deleted content must be removed for certain."));
        if (r.changes.empty()) {
            ImGui::TextDisabled("%s", T("No file content changes detected."));
        } else if (ImGui::BeginTable("##update-preview-table", 3,
                                     ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                         ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                                     ImVec2(0, 150))) {
            ImGui::TableSetupColumn(T("Change"), ImGuiTableColumnFlags_WidthFixed, 90);
            ImGui::TableSetupColumn(T("Path"), ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn(T("Size"), ImGuiTableColumnFlags_WidthFixed, 90);
            ImGui::TableHeadersRow();
            constexpr std::size_t kMaxShown = 200;
            const std::size_t shown = std::min(r.changes.size(), kMaxShown);
            for (std::size_t i = 0; i < shown; ++i) {
                const auto& item = r.changes[i];
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(engine::update_action_name(item.action));
                ImGui::TableSetColumnIndex(1);
                if (!item.from_path.empty())
                    ImGui::Text("%s -> %s", item.from_path.c_str(), item.path.c_str());
                else
                    ImGui::TextUnformatted(item.path.c_str());
                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(format_bytes(item.size).c_str());
            }
            ImGui::EndTable();
            if (r.changes.size() > kMaxShown)
                ImGui::TextDisabled("%s %zu %s", T("... and"), r.changes.size() - kMaxShown, T("more"));
        }

        ImGui::Separator();
        ImGui::BeginDisabled(update_running);
        if (ImGui::Button(T("Update archive"))) {
            if (m.start_update(ui.update_archive, ui.update_inputs, false, ui.update_check_content,
                               ui.update_keep_deleted, ui.update_archive_profile)) {
                ui.show_update = false;
                ui.focus_jobs = true;
            }
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button(T("Cancel"))) {
            m.clear_update_preview();
            ui.show_update = false;
        }
    }
    ImGui::End();
}

} // namespace

void explorer_show(const Model& m, UiState& ui, std::size_t entry) {
    explorer_sync(m, ui);
    if (entry >= m.entries().size())
        return;
    ui.entry_filter[0] = '\0';
    ui.explorer_problems_only = false;
    explorer_go(m, ui, m.entries()[entry].parent);
    explorer_select(m, ui, entry);
    ui.focus_archive = true;
    ui.explorer_reveal = true;
}

void apply_theme(const std::string& theme) {
    active_palette() = theme_palette(theme);
    if (theme == "light") {
        ImGui::StyleColorsLight();
    } else if (theme == "high_contrast") {
        ImGui::StyleColorsDark();
        auto& c = ImGui::GetStyle().Colors;
        c[ImGuiCol_Text] = ImVec4(1, 1, 1, 1);
        c[ImGuiCol_WindowBg] = c[ImGuiCol_ChildBg] = c[ImGuiCol_PopupBg] = ImVec4(0, 0, 0, 1);
        c[ImGuiCol_Border] = ImVec4(1, 1, 1, 1);
        c[ImGuiCol_FrameBg] = ImVec4(0.1f, 0.1f, 0.1f, 1);
        c[ImGuiCol_Button] = c[ImGuiCol_Header] = ImVec4(0.0f, 0.25f, 0.55f, 1);
        c[ImGuiCol_ButtonHovered] = c[ImGuiCol_HeaderHovered] = ImVec4(0.0f, 0.4f, 0.8f, 1);
        c[ImGuiCol_CheckMark] = c[ImGuiCol_SliderGrab] = ImVec4(1, 0.9f, 0, 1);
        c[ImGuiCol_TextDisabled] = ImVec4(0.8f, 0.8f, 0.8f, 1);
        ImGui::GetStyle().FrameBorderSize = 1.0f;
    } else {
        ImGui::StyleColorsDark();
    }
}

void draw(Model& m, UiState& ui, Platform& platform) {
    // Monitor samples twice a second; the status bar shows the latest.
    if (const double now = ImGui::GetTime(); now >= ui.next_sample) {
        ui.usage = sample_process_usage();
        m.sample_monitor(now, ui.usage.resident_bytes, ui.usage.cpu_percent);
        ui.next_sample = now + 0.5;
    }
    ImGui::GetStyle().FontScaleMain = static_cast<float>(m.settings().gui.font_scale);
    if (!m.password_wanted().empty() && !ImGui::IsPopupOpen(T("Archive password")))
        ImGui::OpenPopup(T("Archive password"));
    if (ImGui::BeginPopupModal(T("Archive password"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("%s\n%s", utf8_from_path(m.password_wanted()).c_str(),
                    T("is encrypted. Type its password."));
        if (ImGui::IsWindowAppearing())
            ImGui::SetKeyboardFocusHere();
        const bool entered = ImGui::InputText(
            T("Password##archive"), m.archive_password_input.data(), m.archive_password_input.capacity(),
            ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
        if (ImGui::Button(T("Open")) || entered) {
            m.submit_archive_password();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(T("Cancel"))) {
            m.cancel_archive_password();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (ImGui::BeginMainMenuBar()) {
        if (ImGui::BeginMenu(T("File"))) {
            if (ImGui::MenuItem(T("Add files to the list...")))
                pick_files_ui(m, ui, platform, false,
                              [](Model& mm, UiState&, const auto& p) { mm.add_inputs(p); });
            if (ImGui::MenuItem(T("Add folder to the list...")))
                pick_folders_ui(m, ui, platform,
                                [](Model& mm, UiState&, const auto& p) { mm.add_inputs(p); });
            if (ImGui::MenuItem(T("Open archive..."), "Ctrl+O"))
                pick_archive(m, platform, [](Model& mm, const auto& p) { mm.open_archive(p); });
            if (ImGui::MenuItem(T("Update archive..."))) {
                ui.show_update = true;
                if (ui.update_archive.empty() && !m.archive_path().empty())
                    ui.update_archive = m.archive_path();
                if (ui.update_inputs.empty()) {
                    for (const auto& it : m.inputs())
                        ui.update_inputs.push_back(it.path);
                }
            }
            if (ImGui::MenuItem(T("Repair archive...")))
                pick_archive(m, platform, [](Model& mm, const auto& p) { mm.start_repair(p); });
            if (ImGui::MenuItem(T("Create archive"), "F6", false, m.create_readiness().ready()))
                trigger_create(m, ui);
            if (ImGui::MenuItem(T("Extract all"), "F7", false,
                                m.summary() && !m.extract_options.destination.empty()))
                trigger_extract_all(m, ui);
            ImGui::Separator();
            if (ImGui::MenuItem(T("Settings...")))
                ui.show_settings = true;
            if (ImGui::MenuItem(T("Open configuration folder")))
                platform.reveal(m.config_dir());
            ImGui::Separator();
            if (ImGui::MenuItem(T("Exit"), "Alt+F4")) {
                if (m.busy())
                    ui.confirm_quit_busy = true;
                else
                    ui.request_quit = true;
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(T("View"))) {
            ImGui::MenuItem(T("Messages"), nullptr, &ui.show_log);
            if (ImGui::MenuItem(T("Dashboard")))
                ui.focus_dashboard = true;
            if (ImGui::MenuItem(T("Create archive")))
                ui.focus_create = true;
            if (ImGui::MenuItem(T("Archive")))
                ui.focus_archive = true;
            if (ImGui::MenuItem(T("Algorithms")))
                ui.focus_algorithms = true;
            if (ImGui::MenuItem(T("Transformations")))
                ui.focus_transforms = true;
            if (ImGui::MenuItem(T("Resources")))
                ui.focus_resources = true;
            if (ImGui::MenuItem(T("Strategy planner")))
                ui.focus_planner = true;
            if (ImGui::MenuItem(T("Format policies")))
                ui.focus_policies = true;
            if (ImGui::MenuItem(T("Profiles")))
                ui.focus_profiles = true;
            if (ImGui::MenuItem(T("Jobs")))
                ui.focus_jobs = true;
            if (ImGui::MenuItem(T("Monitor")))
                ui.focus_monitor = true;
            if (ImGui::MenuItem(T("Benchmark")))
                ui.focus_bench = true;
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu(T("Help"))) {
            if (ImGui::MenuItem(T("Self-test...")))
                ui.show_selftest = true;
            if (ImGui::MenuItem(T("About")))
                ui.show_about = true;
            ImGui::EndMenu();
        }
        const JobStatus s = m.status();
        if (s.kind != JobKind::none) {
            ImGui::Separator();
            const auto n = m.jobs().size();
            ImGui::Text("%s %s%s", job_kind_name(s.kind),
                        s.fraction >= 0 ? std::format("{:.0f}%", s.fraction * 100).c_str() : "...",
                        n > 1 ? std::format(" (+{})", n - 1).c_str() : "");
        }
        if (m.queue_paused()) {
            ImGui::Separator();
            ImGui::TextColored(col_warning(), "%s", T("queue paused"));
        }
        ImGui::Separator();
        ImGui::TextDisabled("%s %s  CPU %.0f%%", T("Memory"), format_bytes(ui.usage.resident_bytes).c_str(),
                            ui.usage.cpu_percent);
        ImGui::EndMainMenuBar();
    }
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_O))
        pick_archive(m, platform, [](Model& mm, const auto& p) { mm.open_archive(p); });
    if (!ImGui::GetIO().WantTextInput && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        if (ImGui::IsKeyPressed(ImGuiKey_F6, false))
            trigger_create(m, ui);
        if (ImGui::IsKeyPressed(ImGuiKey_F7, false))
            trigger_extract_all(m, ui);
    }

    const ImGuiID dock = ImGui::GetID("PackerDockSpace");
    if (ui.build_default_layout) {
        // First run (no saved layout): the dashboard and Create on the left,
        // Archive and the tool panels on the right, Messages along the bottom.
        ui.build_default_layout = false;
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::DockBuilderRemoveNode(dock);
        ImGui::DockBuilderAddNode(dock, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodeSize(dock, vp->WorkSize);
        ImGuiID main = dock;
        const ImGuiID bottom = ImGui::DockBuilderSplitNode(main, ImGuiDir_Down, 0.2f, nullptr, &main);
        ImGuiID right = 0;
        const ImGuiID left = ImGui::DockBuilderSplitNode(main, ImGuiDir_Left, 0.48f, nullptr, &right);
        ImGui::DockBuilderDockWindow(T("Dashboard"), left);
        ImGui::DockBuilderDockWindow(T("Create archive"), left);
        ImGui::DockBuilderDockWindow(T("Archive"), right);
        ImGui::DockBuilderDockWindow(T("Algorithms"), right);
        ImGui::DockBuilderDockWindow(T("Transformations"), right);
        ImGui::DockBuilderDockWindow(T("Resources"), right);
        ImGui::DockBuilderDockWindow(T("Strategy planner"), right);
        ImGui::DockBuilderDockWindow(T("Format policies"), right);
        ImGui::DockBuilderDockWindow(T("Profiles"), right);
        ImGui::DockBuilderDockWindow(T("Jobs"), right);
        ImGui::DockBuilderDockWindow(T("Monitor"), right);
        ImGui::DockBuilderDockWindow(T("Benchmark"), right);
        ImGui::DockBuilderDockWindow(T("Messages"), bottom);
        ImGui::DockBuilderFinish(dock);
    }
    ImGui::DockSpaceOverViewport(dock, nullptr, ImGuiDockNodeFlags_None);
    dashboard_panel(m, ui, platform);
    create_panel(m, ui, platform);
    archive_panel(m, ui, platform);
    algorithms_panel(m, ui);
    transforms_panel(m, ui);
    resources_panel(m, ui);
    planner_panel(m, ui);
    policy_panel(m, ui);
    profiles_panel(m, ui, platform);
    jobs_panel(m, ui, platform);
    monitor_panel(m, ui);
    bench_panel(m, ui, platform);
    log_panel(m, ui, platform);
    selftest_window(m, ui);
    about_window(ui);
    settings_window(m, ui, platform);
    update_window(m, ui, platform);
    if (ui.confirm_overwrite_archive) {
        ImGui::OpenPopup(T("Replace archive?"));
        ui.confirm_overwrite_archive = false;
    }
    if (ImGui::BeginPopupModal(T("Replace archive?"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("%s\n%s", utf8_from_path(m.output).c_str(), T("already exists. Replace it?"));
        if (ImGui::Button(T("Replace"))) {
            m.start_create(true);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(T("Keep existing file")))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (ui.confirm_overwrite_extract) {
        ImGui::OpenPopup(T("Overwrite files?"));
        ui.confirm_overwrite_extract = false;
    }
    if (ImGui::BeginPopupModal(T("Overwrite files?"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(T("Existing files in the destination will be replaced."));
        if (ImGui::Button(T("Overwrite"))) {
            if (m.start_extract(ui.confirm_overwrite_extract_selected))
                ui.extract_reveal = m.extract_generation() + 1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(T("Cancel")))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (ui.confirm_quit_busy) {
        ImGui::OpenPopup(T("Jobs are still running"));
        ui.confirm_quit_busy = false;
    }
    if (ImGui::BeginPopupModal(T("Jobs are still running"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(T("Closing now will cancel running and queued jobs."));
        if (ImGui::Button(T("Cancel jobs and quit"))) {
            ui.request_quit = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(T("Keep running")))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    for (auto& n : m.take_notifications()) {
        ui.toasts.push_back({std::move(n), ImGui::GetTime() + 8.0});
        platform.attention();
    }
    toasts(ui);
}

} // namespace packer::gui
