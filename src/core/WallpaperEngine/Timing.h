#pragma once

#include <atomic>
#include <cstdint>
#include <string>

/**
 * Phase timers: where a project's load and its renderer's build spend their time, as one JSON line each.
 *
 * Off unless `WPENGINE_TIMING` is set (not empty, not `0`) when a project loads (`wp_project_load_*`). Then the
 * project's load writes `{"timing":"load","project_load":…,"io":…,…}` and its first `wp_render_frame` (the build
 * and its first draw) `{"timing":"first_frame",…,"build_total":…,"programs":…,"pairs":…}` to stderr, times in ms.
 *
 * A phase counts only the thread that loads or builds (the texture pool's decodes run beside it and are not
 * summed), and a phase opened inside another is subtracted from the outer one, so the phases never add up to more
 * than the total: `io` (file opens and whole-file reads, the shader cache's reads and writes), `shader_text` (a pass's shader
 * units: includes, combos, the text passes), `glsl` (glslang + SPIRV-Cross, or the shader cache's hit),
 * `gl_compile` (the driver's compile and link of a pass's program; `gl_compile_first` for a vertex + fragment pair
 * the build hadn't linked yet, `gl_compile_repeat` for one it had), `texture` (a texture's parse, decode or upload
 * on the building thread), `texture_finish` (the wait for the deferred uploads at the build's end), `first_draw`.
 * `programs` counts the passes' links, `pairs` the distinct vertex + fragment texts among them.
 *
 * Nothing the renderer does depends on it, and off it costs each timed call one relaxed atomic load.
 */
namespace WallpaperEngine::Timing {
enum class Phase : int {
    Io,
    ShaderText,
    Glsl,
    GlCompileFirst,
    GlCompileRepeat,
    Texture,
    TextureFinish,
    FirstDraw,
    Count
};

namespace detail {
extern std::atomic<bool> g_enabled;
struct Record;
} // namespace detail

/** Reads `WPENGINE_TIMING`; called when a project loads */
void configure () noexcept;
/** True while `WPENGINE_TIMING` asked for the timers */
[[nodiscard]] inline bool enabled () noexcept { return detail::g_enabled.load (std::memory_order_relaxed); }

/** Times one phase on a thread a Collect is open on; a nested scope's time is the inner phase's alone */
class Scope {
public:
    explicit Scope (Phase phase) noexcept : Scope (phase, enabled ()) {}
    /** `on`: enabled () as the caller read it (one load for both) */
    Scope (Phase phase, bool on) noexcept : m_phase (phase) {
	if (on) {
	    begin ();
	}
    }
    ~Scope () {
	if (m_record != nullptr) {
	    end ();
	}
    }
    Scope (const Scope&) = delete;
    Scope& operator= (const Scope&) = delete;

private:
    void begin () noexcept;
    void end () noexcept;

    Phase m_phase;
    detail::Record* m_record = nullptr;
    Scope* m_outer = nullptr;
    int64_t m_start = 0;
    int64_t m_inner = 0;
};

/** A pass program's compile and link: `gl_compile_first` for a pair this record hasn't seen, else a repeat */
class ProgramScope {
public:
    ProgramScope (const std::string& vertex, const std::string& fragment) noexcept :
	ProgramScope (vertex, fragment, enabled ()) {}
    ProgramScope (const ProgramScope&) = delete;
    ProgramScope& operator= (const ProgramScope&) = delete;

private:
    ProgramScope (const std::string& vertex, const std::string& fragment, bool on) noexcept :
	m_scope (on ? classify (vertex, fragment) : Phase::GlCompileFirst, on) {}
    static Phase classify (const std::string& vertex, const std::string& fragment) noexcept;
    Scope m_scope;
};

/**
 * Collects the phases timed on this thread while it lives and writes them as `{"timing": name, …, total: …}` to
 * stderr at its end; a no-op when the timers are off
 */
class Collect {
public:
    Collect (const char* name, const char* total) noexcept;
    ~Collect ();
    Collect (const Collect&) = delete;
    Collect& operator= (const Collect&) = delete;

private:
    detail::Record* m_record = nullptr;
    detail::Record* m_previous = nullptr;
};
} // namespace WallpaperEngine::Timing
