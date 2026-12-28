// packer-gui entry point: SDL3 window + renderer, Dear ImGui frame loop.
// The loop sleeps in SDL_WaitEventTimeout while nothing changes; engine
// threads wake it through a user event when they post results.
#include "archive/reader.hpp"
#include "config/layout.hpp"
#include "config/settings.hpp"
#include "core/build_info.hpp"
#include "core/unicode.hpp"
#include "gui/i18n.hpp"
#include "gui/model.hpp"
#include "gui/platform.hpp"
#include "gui/views.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>
#include <implot.h>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {

namespace stdfs = std::filesystem;
using packer::gui::JobKind;
using packer::gui::JobState;
using packer::gui::Model;

struct Options {
    bool software = false;
    bool smoke = false;
    bool smoke_renderer = false;
    stdfs::path smoke_dir;
    stdfs::path config_dir;
    std::vector<stdfs::path> paths;
    std::string error;
};

Options parse_args(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--software-renderer")
            o.software = true;
        else if (a == "--smoke-renderer")
            o.smoke_renderer = true;
        else if (a == "--smoke-test" && i + 1 < argc) {
            o.smoke = true;
            o.smoke_dir = packer::gui::path_from_utf8(argv[++i]);
        } else if (a == "--config-dir" && i + 1 < argc)
            o.config_dir = packer::gui::path_from_utf8(argv[++i]);
        else if (a.starts_with("--"))
            o.error = "unknown option " + a;
        else
            o.paths.push_back(packer::gui::path_from_utf8(argv[i]));
    }
    return o;
}

stdfs::path executable_dir() {
    const char* base = SDL_GetBasePath();
    return base ? packer::gui::path_from_utf8(base) : stdfs::path();
}

void report(const std::string& text, bool error) {
#if defined(_WIN32)
    // A GUI-subsystem process started from a console has no standard handles
    // unless they were redirected; attach to the parent's console then.
    static const bool attached = [] {
        const HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
        if (h != nullptr && h != INVALID_HANDLE_VALUE)
            return false;
        if (!AttachConsole(ATTACH_PARENT_PROCESS))
            return false;
        FILE* f = nullptr;
        (void)freopen_s(&f, "CONOUT$", "w", stdout);
        (void)freopen_s(&f, "CONOUT$", "w", stderr);
        return true;
    }();
    (void)attached;
#endif
    (void)std::fputs((text + "\n").c_str(), error ? stderr : stdout);
    (void)std::fflush(error ? stderr : stdout);
}

// The SDL user event that wakes the frame loop.
Uint32 g_wake_event = 0;

std::string load_fonts(float scale) {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    ImFont* font = nullptr;
    std::string loaded;
    std::error_code ec;
    auto try_base = [&](const stdfs::path& p, float px) -> bool {
        if (!stdfs::exists(p, ec))
            return false;
        const std::string utf8 = packer::gui::utf8_from_path(p);
        font = io.Fonts->AddFontFromFileTTF(utf8.c_str(), px, &cfg);
        if (font) {
            loaded = utf8;
            return true;
        }
        return false;
    };
    auto try_merge = [&](const stdfs::path& p, float px) {
        if (!font || !stdfs::exists(p, ec))
            return;
        ImFontConfig merge;
        merge.MergeMode = true;
        const std::string utf8 = packer::gui::utf8_from_path(p);
        io.Fonts->AddFontFromFileTTF(utf8.c_str(), px, &merge);
    };
#if defined(_WIN32)
    wchar_t windir[MAX_PATH];
    const UINT n = GetWindowsDirectoryW(windir, MAX_PATH);
    const stdfs::path win_fonts = (n > 0 && n < MAX_PATH) ? stdfs::path(windir) / "Fonts" : stdfs::path{};
    const auto candidates = packer::gui::platform_font_candidates("windows", win_fonts);
    const float font_px = 17.0f * scale;
#elif defined(__APPLE__)
    const auto candidates = packer::gui::platform_font_candidates("macos");
    const float font_px = 16.0f * scale;
#else
    const auto candidates = packer::gui::platform_font_candidates("linux");
    const float font_px = 16.0f * scale;
#endif
    if (const auto base = packer::gui::first_existing_font(candidates.base))
        try_base(*base, font_px);
    for (const auto& cjk : candidates.cjk)
        try_merge(cjk, font_px);
    if (!font) {
        ImFontConfig def;
        def.SizePixels = 13.0f * scale;
        io.Fonts->AddFontDefault(&def);
        loaded = "built-in default ASCII font (no system font found)";
    }
    return loaded;
}

// --smoke-test: drives a complete create -> open -> verify -> extract cycle,
// an analysis comparing two profiles, and the self-test through the Model
// while rendering real frames, then exits 0 on success.
class SmokeTest {
public:
    explicit SmokeTest(stdfs::path dir) : dir_(std::move(dir)) {}

    // Returns false while still running; sets `ok` when finished.
    bool step(Model& m, packer::gui::UiState& ui, int frame, SDL_Window* window) {
        if (stage_ == 26) {
            // App7-A6 busy-quit & App7-B15 file drop while Model::busy() is true.
            // Note: `frame` increments before smoke.step(), so the first tick here sees d == 1.
            const int d = frame - busy_start_frame_;
            if (d == 1) {
                if (!m.busy())
                    return fail("expected model to be busy during busy-quit/drop stage");
                drop_path_ = dir_ / "dropped-while-busy.txt";
                {
                    std::ofstream df(drop_path_, std::ios::binary);
                    df << "dropped while busy payload\n";
                }
                drop_buf_ = packer::gui::utf8_from_path(drop_path_);
                SDL_Event close_ev{};
                close_ev.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
                close_ev.window.windowID = SDL_GetWindowID(window);
                SDL_PushEvent(&close_ev);
                SDL_Event drop_ev{};
                drop_ev.type = SDL_EVENT_DROP_FILE;
                drop_ev.drop.data = drop_buf_.c_str();
                SDL_PushEvent(&drop_ev);
                SDL_Event done_ev{};
                done_ev.type = SDL_EVENT_DROP_COMPLETE;
                SDL_PushEvent(&done_ev);
                return false;
            }
            if (d == 3) {
                if (!m.busy())
                    return fail("job finished prematurely before busy-quit/drop assertions");
                if (ui.request_quit)
                    return fail("busy close request quit immediately without confirmation");
                if (ui.confirm_quit_busy)
                    return fail("confirm_quit_busy modal did not consume and open popup");
                const bool has_drop = std::any_of(m.inputs().begin(), m.inputs().end(),
                                                  [&](const auto& it) { return it.path == drop_path_; });
                if (!has_drop)
                    return fail("file dropped while busy was not added to inputs");
                // Dismiss "Jobs are still running" modal and cancel temporary busy job cleanly.
                ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
                m.cancel();
                m.pause_queue(false);
                ++stage_;
                return false;
            }
            return false;
        }
        if (stage_ == 27) {
            ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
            if (m.busy())
                return false;
            ok = true;
            return true;
        }
        if (m.busy())
            return false;
        switch (stage_) {
        case 0: {
            std::error_code ec;
            stdfs::remove_all(dir_, ec);
            write_smoke_input(dir_ / "input");
            m.add_inputs({dir_ / "input"});
            m.output = dir_ / "smoke.pkra";
            m.recovery_percent = 10;
            m.select_codec("zstd");
            set_notify_after(
                m, packer::config::Settings{}.gui.notify_after_seconds); // in case a failed run left 0
            ++stage_;
            return false;
        }
        case 1:
            if (!m.totals().ready)
                return false;
            if (std::none_of(m.messages().begin(), m.messages().end(), [](const auto& msg) {
                    return msg.text.find(
                               "saved window layout was not used because it was saved by another version") !=
                           std::string::npos;
                }))
                return fail("the earlier build's window layout was not replaced by the default layout");
            if (!m.create_readiness().ready())
                return fail("create not ready: " + join(m.create_readiness().problems));
            if (!m.start_create(true))
                return fail("start_create refused");
            ++stage_;
            return false;
        case 2: {
            const auto& lc = m.last_create();
            if (!lc)
                return fail("creation failed (see messages)");
            if (!lc->post_write_verified)
                return fail("post-write verification did not run");
            m.open_archive(dir_ / "smoke.pkra");
            ++stage_;
            return false;
        }
        case 3:
            if (!m.summary())
                return fail("archive did not open");
            if (m.entries().size() != 42)
                return fail("expected 42 entries, got " + std::to_string(m.entries().size()));
            if (!m.start_verify(false))
                return fail("start_verify refused");
            ++stage_;
            return false;
        case 4:
            if (const auto& lv = m.last_verify(); !lv || !lv->ok())
                return fail("verification failed");
            m.extract_options.destination = dir_ / "output";
            if (!m.start_extract(false))
                return fail("start_extract refused");
            ++stage_;
            return false;
        case 5: {
            const auto& lx = m.last_extract();
            if (!lx || !lx->ok())
                return fail("extraction failed");
            if (lx->files != 40)
                return fail("expected 40 restored files");
            m.compare_profiles = {"Quick"};
            if (!m.start_analyze())
                return fail("start_analyze refused");
            ++stage_;
            return false;
        }
        case 6: {
            const auto& la = m.last_analysis();
            if (!la)
                return fail("analysis failed (see messages)");
            if (la->estimates.size() != 2)
                return fail("expected estimates for two profiles");
            if (la->files != 40)
                return fail("analysis did not see 40 files");
            if (m.analysis_stale())
                return fail("analysis is stale right after it ran");
            if (!m.start_selftest())
                return fail("start_selftest refused");
            ++stage_;
            return false;
        }
        case 7:
            if (const auto& ls = m.last_selftest(); !ls || !ls->ok())
                return fail("self-test failed (see messages)");
            // Four jobs queued at once, run through the queue;
            // the creation last, so the monitor shows its statistics.
            history_before_ = m.history().size();
            m.pause_queue(true);
            m.extract_options.destination = dir_ / "output2";
            m.output = dir_ / "smoke-queued.pkra";
            if (!m.start_verify(false) || !m.start_verify(true) || !m.start_extract(false) ||
                !m.start_create(false))
                return fail("queueing refused");
            if (m.jobs().size() != 4)
                return fail("expected four queued jobs");
            m.pause_queue(false);
            ++stage_;
            return false;
        case 8: {
            const auto& h = m.history();
            if (h.size() != std::min<std::size_t>(history_before_ + 4, Model::kHistoryLimit))
                return fail("the four queued jobs are not in the history");
            for (std::size_t i = h.size() - 4; i < h.size(); ++i)
                if (h[i].state != JobState::done)
                    return fail("queued job failed: " + h[i].summary);
            if (auto r = m.export_report(h.back().id, dir_ / "job-report.json"); !r)
                return fail("report export failed: " + r.error().message);
            ui.job_selected = h.back().id;
            // The monitor sampled the jobs and kept the last one's statistics.
            if (m.monitor().empty())
                return fail("the monitor took no samples");
            const auto st = m.job_statistics();
            if (!st || st->id != h.back().id || st->kind != JobKind::create || st->stats.blocks_done == 0 ||
                st->stats.stage_seconds.empty())
                return fail("the monitor has no statistics of the queued creation");
            std::ifstream log_in(m.log_file(), std::ios::binary | std::ios::ate);
            if (!log_in || log_in.tellg() <= 0)
                return fail("the diagnostic log was not written");
            frames_at_end_ = frame;
            ++stage_;
            return false;
        }
        case 9:
            // Keep rendering with the result panels visible, then with each
            // tool panel in front (see capture_name).
            switch (frame - frames_at_end_) {
            case 1:
                ui.focus_create = true;
                break; // the creation's result
            case 4:
                ui.focus_algorithms = true;
                ui.codec_selected = "lzma2";
                break;
            case 9:
                ui.focus_planner = true;
                break;
            case 14:
                ui.focus_resources = true;
                break;
            case 19:
                ui.focus_profiles = true;
                ui.profile_selected = "Balanced";
                ui.compare_with = "Quick";
                break;
            case 24:
                ui.show_selftest = true;
                break;
            case 29:
                ui.show_selftest = false;
                ui.focus_transforms = true;
                break;
            case 34:
                ui.focus_jobs = true;
                break;
            case 39:
                ui.focus_monitor = true;
                break;
            case 44: // the log viewer: every severity, filtered by a search
                ui.log_show[0] = true;
                (void)std::snprintf(ui.log_search, sizeof(ui.log_search), "%s", "job");
                break;
            case 49: // format policies: rules of each aspect, an override, and the tester
                ui.focus_policies = true;
                m.tuning.format_rules = {{"*.tmp", "exclude"},
                                         {"dir:sub", "solid:sub-files"},
                                         {"path:input/sub/file1*", "store", 5},
                                         {"type:text", "codec:zstd"}};
                (void)std::snprintf(ui.rule_test, sizeof(ui.rule_test), "%s", "input/sub/file1.txt");
                (void)std::snprintf(ui.rule_files, sizeof(ui.rule_files), "%s", "file3.txt");
                break;
            case 54:
                ui.show_about = true;
                break; // version, formats, capabilities, notices
            case 59:   // settings: ceilings, temporary storage, notifications, log
                ui.show_about = false;
                ui.show_settings = true;
                break;
            case 64:
                ui.show_settings = false;
                break;
            default:
                break;
            }
            if (frame - frames_at_end_ < 65)
                return false;
            {
                const auto lines = m.explain_rules("input/sub/file1.txt", false);
                if (std::find(lines.begin(), lines.end(), "solid group: 'sub-files'") == lines.end())
                    return fail("the rule tester does not apply the directory rule");
            }
            {
                // The explorer on a damaged copy: one byte
                // in the middle of a block's payload.
                const auto damaged = dir_ / "smoke-damaged.pkra";
                std::error_code ec;
                stdfs::copy_file(dir_ / "smoke.pkra", damaged, stdfs::copy_options::overwrite_existing, ec);
                if (ec)
                    return fail("cannot copy the archive: " + ec.message());
                std::uint64_t at = 0;
                {
                    auto r = packer::archive::ArchiveReader::open(damaged);
                    if (!r || r->index().blocks.empty())
                        return fail("cannot read the archive's blocks");
                    const auto& b = r->index().blocks.front();
                    if (b.stored_size < 1024)
                        return fail("the first block is too small to damage safely");
                    at = b.offset + b.stored_size / 2; // past the block header
                }
                std::fstream f(damaged, std::ios::in | std::ios::out | std::ios::binary);
                f.seekg(static_cast<std::streamoff>(at));
                const char c = static_cast<char>(f.get());
                f.seekp(static_cast<std::streamoff>(at));
                f.put(static_cast<char>(c ^ 0x5a));
                if (!f)
                    return fail("cannot damage the copy");
            }
            m.open_archive(dir_ / "smoke-damaged.pkra");
            ++stage_;
            return false;
        case 10:
            if (m.archive_path() != dir_ / "smoke-damaged.pkra")
                return fail("the damaged copy did not open");
            if (!m.start_verify(true))
                return fail("start_verify refused");
            ++stage_;
            return false;
        case 11: {
            if (const auto& lv = m.last_verify(); !lv || lv->ok())
                return fail("the structure check found no damage");
            if (m.problem_entries() == 0)
                return fail("no entries are marked as damaged");
            const auto& es = m.entries();
            std::size_t shown = es.size();
            for (std::size_t i = 0; i < es.size() && shown == es.size(); ++i)
                if (!es[i].problem.empty() && es[i].parent != 0)
                    shown = i; // one in a folder
            if (shown == es.size())
                return fail("no damaged entry inside a folder");
            packer::gui::explorer_show(m, ui, shown);
            if (!ui.explorer_details || ui.explorer_details->blocks.empty())
                return fail("the explorer has no details of the damaged entry");
            explorer_frame_ = frame;
            ++stage_;
            return false;
        }
        case 12:
            if (frame - explorer_frame_ < 6)
                return false;
            // The comparison interface: three codecs and an
            // ablation pair on the "sub" folder, two runs each.
            m.bench.inputs = {dir_ / "input" / "sub"};
            m.bench.codecs = {"store", "zstd:level=3", "lzma2"};
            m.bench.ablate = {"deduplication"};
            m.bench.repetitions = 2;
            ui.focus_bench = true;
            if (!m.start_bench())
                return fail("start_bench refused");
            ++stage_;
            return false;
        case 13: {
            const auto& lb = m.last_bench();
            if (!lb)
                return fail("the benchmark failed (see messages)");
            const auto& r = *lb;
            if (r.results.size() != 5)
                return fail("expected five benchmark candidates");
            for (const auto& x : r.results)
                if (!x.ok())
                    return fail("benchmark candidate failed: " + x.label + ": " + x.error +
                                x.round_trip_note);
            if (r.files != 20)
                return fail("the benchmark did not see the 20 files of 'sub'");
            ui.focus_bench = true;
            bench_frame_ = frame;
            ++stage_;
            return false;
        }
        case 14:
            if (frame - bench_frame_ < 6)
                return false;
            // A completion notice: every job is announced
            // while the threshold is 0.
            set_notify_after(m, 0);
            m.output = dir_ / "smoke-notify.pkra";
            if (!m.start_repair(dir_ / "smoke-damaged.pkra") || !m.start_create(true))
                return fail("start_repair or start_create refused");
            ++stage_;
            return false;
        case 15:
            set_notify_after(m, packer::config::Settings{}.gui.notify_after_seconds);
            if (std::none_of(ui.toasts.begin(), ui.toasts.end(), [](const auto& t) {
                    return t.notice.kind == JobKind::create && t.notice.state == JobState::done;
                }))
                return fail("the finished creation was not announced");
            if (const auto whole = file_bytes(dir_ / "smoke.pkra");
                whole.empty() || file_bytes(dir_ / "smoke-damaged.repaired.pkra") != whole)
                return fail("the damaged copy was not repaired to the archive it was made from");
            // The dashboard with the creation's figures.
            if (const auto d = m.dashboard();
                !d.have_sizes || d.live || d.output_bytes == 0 || d.budgets.empty())
                return fail("the dashboard shows no figures of the last creation");
            ui.focus_dashboard = true;
            dashboard_frame_ = frame;
            ++stage_;
            return false;
        case 16: {
            if (frame - dashboard_frame_ < 6)
                return false;
            // Per-item results: the damaged copy extracted past
            // failures into a folder that already holds one of its files.
            std::error_code ec;
            stdfs::create_directories(dir_ / "output-damaged" / "input", ec);
            std::ofstream(dir_ / "output-damaged" / "input" / "file0.txt", std::ios::binary) << "kept";
            m.extract_options.destination = dir_ / "output-damaged";
            m.extract_options.existing = packer::engine::ExistingPolicy::skip;
            m.extract_options.continue_on_error = true;
            if (!m.start_extract(false))
                return fail("start_extract refused");
            ++stage_;
            return false;
        }
        case 17: {
            using packer::engine::ItemOutcome;
            const auto& x = m.last_extract();
            if (!x || x->ok())
                return fail("the damaged copy extracted without failures");
            if (x->count(ItemOutcome::skipped) != 1 || x->count(ItemOutcome::failed) == 0 ||
                x->count(ItemOutcome::restored) == 0 || x->items.size() != 42)
                return fail("the extraction does not report restored, skipped, and failed items");
            ui.focus_archive = true;
            ui.extract_reveal = m.extract_generation();
            extract_frame_ = frame;
            ++stage_;
            return false;
        }
        case 18: {
            if (frame - extract_frame_ < 6)
                return false;
            // App7-A3: verify logged font discovery message and existing system font path.
            std::string font_msg;
            for (const auto& msg : m.messages())
                if (msg.text.starts_with("UI font: "))
                    font_msg = msg.text.substr(9);
            if (font_msg.empty())
                return fail("missing UI font discovery log message");
            if (font_msg.find("built-in default") == std::string::npos) {
                std::error_code ec;
                if (!stdfs::exists(packer::gui::path_from_utf8(font_msg.c_str()), ec))
                    return fail("logged UI font does not exist: " + font_msg);
            }
            // Re-open healthy archive for keyboard navigation checks.
            m.open_archive(dir_ / "smoke.pkra");
            ++stage_;
            return false;
        }
        case 19:
            if (!m.summary() || m.archive_path() != dir_ / "smoke.pkra")
                return false;
            ui.focus_archive = true;
            ui.explorer_dir = 0;
            ui.explorer_entry.reset();
            nav_start_frame_ = frame;
            ++stage_;
            return false;
        case 20: {
            // App7-A4: drive keyboard focus/navigation (Tab, Down, Enter/Space) inside Explorer.
            const int elapsed = frame - nav_start_frame_;
            ImGuiIO& io = ImGui::GetIO();
            if (ui.explorer_dir != 0) {
                io.AddKeyEvent(ImGuiKey_Tab, false);
                io.AddKeyEvent(ImGuiKey_DownArrow, false);
                io.AddKeyEvent(ImGuiKey_Enter, false);
                io.AddKeyEvent(ImGuiKey_Space, false);
                confirm_start_frame_ = frame;
                ++stage_;
                return false;
            }
            if (elapsed > 90)
                return fail("Explorer keyboard navigation did not activate a directory");
            const int phase = elapsed % 6;
            if (phase == 0)
                io.AddKeyEvent(ImGuiKey_Tab, true);
            else if (phase == 1)
                io.AddKeyEvent(ImGuiKey_Tab, false);
            else if (phase == 2)
                io.AddKeyEvent(ImGuiKey_DownArrow, true);
            else if (phase == 3)
                io.AddKeyEvent(ImGuiKey_DownArrow, false);
            else if (phase == 4) {
                io.AddKeyEvent(ImGuiKey_Enter, true);
                io.AddKeyEvent(ImGuiKey_Space, true);
            } else {
                io.AddKeyEvent(ImGuiKey_Enter, false);
                io.AddKeyEvent(ImGuiKey_Space, false);
            }
            return false;
        }
        case 21: {
            // App7-A6: exercise destructive confirmation modals (overwrite archive,
            // extract selected, clear history) and verify dismissing leaves state intact.
            // Note: `frame` increments before smoke.step(), so the first tick here sees d == 1.
            const int d = frame - confirm_start_frame_;
            ImGuiIO& io = ImGui::GetIO();
            if (d == 1) {
                m.output = dir_ / "smoke.pkra";
                if (m.start_create(false))
                    return fail("start_create(false) should refuse existing archive");
                ui.focus_create = true;
                return false;
            }
            if (d == 3) {
                ui.confirm_overwrite_archive = true;
                return false;
            }
            if (d == 5) {
                if (ui.confirm_overwrite_archive)
                    return fail("overwrite archive modal did not open");
                io.AddKeyEvent(ImGuiKey_Escape, true);
                return false;
            }
            if (d == 6) {
                io.AddKeyEvent(ImGuiKey_Escape, false);
                if (!m.selected.empty())
                    m.selected[0] = true;
                ui.focus_archive = true;
                return false;
            }
            if (d == 8) {
                ui.confirm_overwrite_extract = true;
                ui.confirm_overwrite_extract_selected = true;
                return false;
            }
            if (d == 10) {
                if (ui.confirm_overwrite_extract)
                    return fail("extract selected overwrite modal did not open");
                io.AddKeyEvent(ImGuiKey_Escape, true);
                return false;
            }
            if (d == 11) {
                io.AddKeyEvent(ImGuiKey_Escape, false);
                if (m.history().empty())
                    return fail("expected non-empty job history before clear confirmation");
                ui.focus_jobs = true;
                return false;
            }
            if (d == 13) {
                ui.confirm_clear_history = true;
                return false;
            }
            if (d == 15) {
                if (ui.confirm_clear_history)
                    return fail("clear history modal did not open");
                if (m.history().empty())
                    return fail("history was cleared before confirmation");
                io.AddKeyEvent(ImGuiKey_Escape, true);
                return false;
            }
            if (d == 16) {
                io.AddKeyEvent(ImGuiKey_Escape, false);
                ++stage_;
                return false;
            }
            return false;
        }
        case 22: {
            // Update archive preview + confirmed update (Item 3).
            std::error_code ec;
            const auto upd_arc = dir_ / "smoke-updated.pkra";
            const auto upd_src = dir_ / "update-src" / "input";
            stdfs::remove_all(dir_ / "update-src", ec);
            stdfs::copy_file(dir_ / "smoke.pkra", upd_arc, stdfs::copy_options::overwrite_existing, ec);
            if (ec)
                return fail("cannot copy smoke archive for update: " + ec.message());
            write_smoke_input(upd_src);
            {
                std::ofstream f(upd_src / "file0.txt", std::ios::binary | std::ios::app);
                f << "updated by gui smoke\n";
            }
            {
                std::ofstream f(upd_src / "added.txt", std::ios::binary);
                f << "added by gui smoke\n";
            }
            stdfs::remove(upd_src / "file2.txt", ec);
            if (ec)
                return fail("cannot remove file2.txt for update smoke: " + ec.message());
            ui.show_update = true;
            ui.update_archive = upd_arc;
            ui.update_inputs = {upd_src};
            ui.update_check_content = true;
            ui.update_keep_deleted = false;
            if (!m.start_update(upd_arc, ui.update_inputs, true, true))
                return fail("start_update dry-run refused");
            update_preview_frame_ = 0;
            ++stage_;
            return false;
        }
        case 23: {
            const auto& prev = m.last_update_preview();
            if (!prev)
                return fail("update preview failed (see messages)");
            if (!prev->report.dry_run || prev->report.added != 1 || prev->report.changed != 1 ||
                prev->report.deleted != 1 || prev->report.unchanged != 38)
                return fail("unexpected update preview counts");
            if (file_bytes(dir_ / "smoke-updated.pkra") != file_bytes(dir_ / "smoke.pkra"))
                return fail("update dry-run modified the archive");
            if (update_preview_frame_ == 0) {
                update_preview_frame_ = frame;
                return false;
            }
            if (frame - update_preview_frame_ < 4)
                return false;
            if (!m.start_update(ui.update_archive, ui.update_inputs, false, ui.update_check_content))
                return fail("start_update refused");
            ++stage_;
            return false;
        }
        case 24: {
            const auto& lu = m.last_update();
            if (!lu)
                return fail("archive update failed (see messages)");
            if (!lu->post_write_verified || lu->added != 1 || lu->changed != 1 || lu->deleted != 1 ||
                lu->unchanged != 38)
                return fail("unexpected update report counts");
            if (file_bytes(dir_ / "smoke-updated.pkra") == file_bytes(dir_ / "smoke.pkra"))
                return fail("archive update left the archive identical");
            ui.show_update = false;
            ++stage_;
            return false;
        }
        case 25:
            m.pause_queue(true);
            m.output = dir_ / "smoke-busy.pkra";
            if (!m.start_create(true) || !m.busy())
                return fail("could not start busy job for busy-quit / file-drop check");
            busy_start_frame_ = frame;
            ++stage_;
            return false;
        default:
            ok = true;
            return true;
        }
    }

    // File name for a frame to save as evidence of what was rendered, or null.
    [[nodiscard]] const char* capture_name(int frame) const noexcept {
        if (stage_ <= 8)
            return nullptr;
        if (stage_ >= 18)
            return frame - extract_frame_ == 4 ? "smoke-extract-items.bmp" : nullptr;
        if (stage_ >= 16)
            return frame - dashboard_frame_ == 4 ? "smoke-dashboard.bmp" : nullptr;
        if (stage_ >= 14)
            return frame - bench_frame_ == 4 ? "smoke-bench.bmp" : nullptr;
        if (stage_ >= 12)
            return stage_ == 12 && frame - explorer_frame_ == 4 ? "smoke-explorer.bmp" : nullptr;
        if (stage_ >= 10)
            return nullptr;
        switch (frame - frames_at_end_) {
        case 3:
            return "smoke-frame.bmp";
        case 8:
            return "smoke-algorithms.bmp";
        case 13:
            return "smoke-planner.bmp";
        case 18:
            return "smoke-resources.bmp";
        case 23:
            return "smoke-profiles.bmp";
        case 28:
            return "smoke-selftest.bmp";
        case 33:
            return "smoke-transforms.bmp";
        case 38:
            return "smoke-jobs.bmp";
        case 43:
            return "smoke-monitor.bmp";
        case 48:
            return "smoke-log.bmp";
        case 53:
            return "smoke-policies.bmp";
        case 58:
            return "smoke-about.bmp";
        case 63:
            return "smoke-settings.bmp";
        default:
            return nullptr;
        }
    }

    [[nodiscard]] bool intercept_busy_quit() const noexcept { return stage_ == 26; }

    bool ok = false;
    std::string error;

private:
    bool fail(std::string why) {
        error = std::move(why);
        return true;
    }
    static std::string join(const std::vector<std::string>& v) {
        std::string s;
        for (const auto& x : v)
            s += (s.empty() ? "" : "; ") + x;
        return s;
    }
    static std::string file_bytes(const stdfs::path& p) {
        std::ifstream f(p, std::ios::binary);
        return {std::istreambuf_iterator<char>(f), {}};
    }
    static void write_smoke_input(const stdfs::path& root) {
        std::error_code ec;
        stdfs::create_directories(root / "sub", ec);
        for (int i = 0; i < 40; ++i) {
            const auto p = (i % 2 != 0 ? root / "sub" : root) / ("file" + std::to_string(i) + ".txt");
            std::ofstream f(p, std::ios::binary);
            for (int k = 0; k < 2000 + i * 37; ++k)
                f << "line " << k << " of file " << i << '\n';
        }
    }
    static void set_notify_after(Model& m, std::uint32_t seconds) {
        if (m.settings().gui.notify_after_seconds == seconds)
            return;
        auto s = m.settings();
        s.gui.notify_after_seconds = seconds;
        m.update_settings(s);
    }
    stdfs::path dir_;
    int stage_ = 0;
    int frames_at_end_ = 0;
    int explorer_frame_ = 0;
    int bench_frame_ = 0;
    int dashboard_frame_ = 0;
    int extract_frame_ = 0;
    int nav_start_frame_ = 0;
    int confirm_start_frame_ = 0;
    int update_preview_frame_ = 0;
    int busy_start_frame_ = 0;
    std::size_t history_before_ = 0;
    stdfs::path drop_path_;
    std::string drop_buf_;
};

} // namespace

int main(int argc, char** argv) {
    Options opt = parse_args(argc, argv);
    if (!opt.error.empty()) {
        report(opt.error + "\nusage: " + std::string(packer::build_info::gui_name) +
                   " [--software-renderer] [--config-dir DIR] [--smoke-test DIR] [archive.pkra | paths to "
                   "add...]",
               true);
        return 2;
    }
    if (opt.smoke || opt.smoke_renderer) {
        // Headless: the offscreen video driver needs no display or GPU.
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
        if (opt.smoke)
            opt.software = true;
    }
    SDL_SetHint(SDL_HINT_APP_NAME, packer::build_info::product_name);
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        report(std::string("cannot initialize the display: ") + SDL_GetError(), true);
        return 1;
    }
    g_wake_event = SDL_RegisterEvents(1);

    float scale =
        opt.smoke ? 1.0f
                  : packer::gui::compute_display_scale(SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay()));
    SDL_Window* window = SDL_CreateWindow(
        packer::build_info::product_name, static_cast<int>(1280 * scale), static_cast<int>(820 * scale),
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN);
    if (!window) {
        report(std::string("cannot create the window: ") + SDL_GetError(), true);
        SDL_Quit();
        return 1;
    }
    SDL_Renderer* renderer = opt.software ? nullptr : SDL_CreateRenderer(window, nullptr);
    if (!renderer)
        renderer = SDL_CreateRenderer(window, SDL_SOFTWARE_RENDERER); // fallback
    if (!renderer) {
        report(std::string("cannot create a renderer: ") + SDL_GetError(), true);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    SDL_SetRenderVSync(renderer, 1);
    SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    if (!opt.smoke && !opt.smoke_renderer)
        SDL_ShowWindow(window);

    std::error_code ec;
    const stdfs::path cfg =
        opt.config_dir.empty() ? packer::config::config_location(executable_dir()).dir : opt.config_dir;
    stdfs::create_directories(cfg, ec);
    packer::gui::load_catalog(cfg / "language.json");

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_DockingEnable;
    io.IniFilename = nullptr; // loaded and saved with a version line (gui/layout.hpp)
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    int status = 0;
    {
        Model model(cfg, [] {
            SDL_Event e{};
            e.type = g_wake_event;
            SDL_PushEvent(&e);
        });
        const ImGuiStyle base_style = ImGui::GetStyle();
        auto apply_scale = [&](float new_scale) {
            scale = new_scale;
            ImGui::GetStyle() = base_style;
            packer::gui::apply_theme(model.settings().gui.theme);
            ImGui::GetStyle().ScaleAllSizes(scale);
            const std::string font_desc = load_fonts(scale);
            model.message(packer::gui::Level::info, "UI font: " + font_desc);
        };
        apply_scale(scale);
        model.message(packer::gui::Level::info, std::string(packer::build_info::product_name) + " " +
                                                    packer::build_info::version + " - " +
                                                    SDL_GetCurrentVideoDriver() + ", renderer " +
                                                    SDL_GetRendererName(renderer));

        packer::gui::Platform platform(window);
        packer::gui::UiState ui;
        // The smoke test starts from a layout of an earlier build (no version
        // line), which must be set aside for the default layout; it saves none.
        const stdfs::path layout_file = opt.smoke ? opt.smoke_dir / "gui-layout.ini" : cfg / "gui-layout.ini";
        if (opt.smoke) {
            stdfs::create_directories(opt.smoke_dir, ec);
            std::ofstream(layout_file, std::ios::binary)
                << "[Window][Archive]\nPos=8,8\nSize=300,200\n\n[Docking][Data]\n";
        }
        {
            const auto layout = packer::config::load_layout(layout_file);
            if (!layout.notice.empty())
                model.message(packer::gui::Level::warning, layout.notice);
            if (!layout.ini.empty())
                ImGui::LoadIniSettingsFromMemory(layout.ini.data(), layout.ini.size());
            ui.build_default_layout = layout.ini.empty();
        }
        bool layout_save_failed = false;
        auto save_layout = [&] {
            if (opt.smoke)
                return;
            std::size_t n = 0;
            const char* text = ImGui::SaveIniSettingsToMemory(&n);
            if (auto s = packer::config::save_layout(layout_file, {text, n}); !s && !layout_save_failed) {
                layout_save_failed = true;
                model.message(packer::gui::Level::warning,
                              "The window layout could not be saved: " + s.error().message);
            }
            io.WantSaveIniSettings = false;
        };
        auto open_paths = [&](const std::vector<stdfs::path>& paths) {
            std::vector<stdfs::path> inputs;
            for (const auto& p : paths) {
                if (p.extension() == ".pkra" && stdfs::is_regular_file(p, ec)) {
                    model.open_archive(p);
                    ui.focus_archive = true;
                } else
                    inputs.push_back(p);
            }
            if (!inputs.empty()) {
                model.add_inputs(inputs);
                ui.focus_create = true;
            }
        };
        if (!opt.paths.empty())
            open_paths(opt.paths);

        SmokeTest smoke(opt.smoke_dir);
        std::vector<stdfs::path> dropped;
        bool running = true;
        int frame = 0;
        auto last_activity = std::chrono::steady_clock::now();
        while (running) {
            // Idle: block until input or a wake event; while a job runs,
            // redraw a few times per second for progress.
            const bool animate =
                model.busy() || opt.smoke ||
                std::chrono::steady_clock::now() - last_activity < std::chrono::milliseconds(300);
            SDL_Event e;
            bool got =
                animate ? SDL_WaitEventTimeout(&e, model.busy() ? 100 : 16) : SDL_WaitEventTimeout(&e, 1000);
            while (got) {
                last_activity = std::chrono::steady_clock::now();
                ImGui_ImplSDL3_ProcessEvent(&e);
                if (e.type == SDL_EVENT_QUIT) {
                    if (model.busy() && (!opt.smoke || smoke.intercept_busy_quit()))
                        ui.confirm_quit_busy = true;
                    else
                        running = false;
                }
                if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                    e.window.windowID == SDL_GetWindowID(window)) {
                    if (model.busy() && (!opt.smoke || smoke.intercept_busy_quit()))
                        ui.confirm_quit_busy = true;
                    else
                        running = false;
                }
                if ((e.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED ||
                     e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED) &&
                    e.window.windowID == SDL_GetWindowID(window) && !opt.smoke) {
                    const float next_scale =
                        packer::gui::compute_display_scale(SDL_GetWindowDisplayScale(window));
                    if (std::abs(next_scale - scale) > 0.01f)
                        apply_scale(next_scale);
                }
                if (e.type == SDL_EVENT_DROP_FILE && e.drop.data)
                    dropped.push_back(packer::gui::path_from_utf8(e.drop.data));
                if (e.type == SDL_EVENT_DROP_COMPLETE && !dropped.empty()) {
                    open_paths(dropped);
                    dropped.clear();
                }
                got = SDL_PollEvent(&e);
            }
            if (model.poll())
                last_activity = std::chrono::steady_clock::now();
            if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED && !opt.smoke)
                continue;

            ImGui_ImplSDLRenderer3_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();
            packer::gui::draw(model, ui, platform);
            ImGui::Render();
            SDL_SetRenderScale(renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
            SDL_SetRenderDrawColor(renderer, 30, 30, 34, 255);
            SDL_RenderClear(renderer);
            ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
            if (const char* name = opt.smoke ? smoke.capture_name(frame) : nullptr) {
                if (SDL_Surface* shot = SDL_RenderReadPixels(renderer, nullptr)) {
                    SDL_SaveBMP(shot, packer::gui::utf8_from_path(opt.smoke_dir / name).c_str());
                    SDL_DestroySurface(shot);
                }
            }
            SDL_RenderPresent(renderer);
            ++frame;
            if (io.WantSaveIniSettings)
                save_layout();

            if (ui.request_quit)
                running = false;
            if (opt.smoke_renderer && frame >= 3) {
                const char* rname = SDL_GetRendererName(renderer);
                if (!rname || std::string_view(rname).find("software") == std::string_view::npos) {
                    report(std::string("software renderer check FAILED: got ") + (rname ? rname : "(null)"),
                           true);
                    status = 1;
                } else {
                    report(std::string("software renderer check passed: ") + rname, false);
                }
                running = false;
            }
            if (opt.smoke && smoke.step(model, ui, frame, window)) {
                running = false;
                if (smoke.ok)
                    report("smoke test passed: " + std::to_string(frame) + " frames rendered", false);
                else {
                    for (const auto& msg : model.messages())
                        report("  " + msg.text, true);
                    report("smoke test FAILED: " + smoke.error, true);
                    status = 1;
                }
            }
            if (opt.smoke && frame > 20000) {
                report("smoke test FAILED: timed out", true);
                status = 1;
                running = false;
            }
        }
        save_layout();
        model.cancel();
        model.wait_idle();
    }

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return status;
}
