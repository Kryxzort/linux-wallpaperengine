#include "Timing.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string_view>
#include <unordered_set>

namespace WallpaperEngine::Timing {
namespace detail {
std::atomic<bool> g_enabled { false };

struct Record {
    const char* name;
    const char* total;
    int64_t start;
    std::array<int64_t, static_cast<size_t> (Phase::Count)> phases {};
    /** the innermost scope open on this thread */
    Scope* top = nullptr;
    size_t programs = 0;
    std::unordered_set<uint64_t> pairs;
};
} // namespace detail

namespace {
thread_local detail::Record* t_record = nullptr;

int64_t now () noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds> (std::chrono::steady_clock::now ().time_since_epoch ())
	.count ();
}

double ms (int64_t ns) noexcept { return static_cast<double> (ns) / 1e6; }
} // namespace

void configure () noexcept {
    const char* env = std::getenv ("WPENGINE_TIMING");
    detail::g_enabled.store (env != nullptr && *env != '\0' && std::strcmp (env, "0") != 0, std::memory_order_relaxed);
}

void Scope::begin () noexcept {
    this->m_record = t_record;
    if (this->m_record == nullptr) {
	return;
    }
    this->m_outer = this->m_record->top;
    this->m_record->top = this;
    this->m_start = now ();
}

void Scope::end () noexcept {
    const int64_t elapsed = now () - this->m_start;
    this->m_record->phases[static_cast<size_t> (this->m_phase)] += elapsed - this->m_inner;
    if (this->m_outer != nullptr) {
	this->m_outer->m_inner += elapsed;
    }
    this->m_record->top = this->m_outer;
}

Phase ProgramScope::classify (const std::string& vertex, const std::string& fragment) noexcept {
    detail::Record* record = t_record;
    if (record == nullptr) {
	return Phase::GlCompileFirst;
    }
    const uint64_t v = std::hash<std::string_view> {} (vertex);
    const uint64_t f = std::hash<std::string_view> {} (fragment);
    const uint64_t key = v ^ (f + 0x9e3779b97f4a7c15ull + (v << 6) + (v >> 2));
    record->programs++;
    try {
	return record->pairs.insert (key).second ? Phase::GlCompileFirst : Phase::GlCompileRepeat;
    } catch (...) {
	return Phase::GlCompileFirst;
    }
}

Collect::Collect (const char* name, const char* total) noexcept {
    if (!enabled ()) {
	return;
    }
    try {
	this->m_record = new detail::Record { .name = name, .total = total, .start = now () };
    } catch (...) {
	return;
    }
    this->m_previous = t_record;
    t_record = this->m_record;
}

Collect::~Collect () {
    if (this->m_record == nullptr) {
	return;
    }
    const detail::Record& r = *this->m_record;
    const int64_t total = now () - r.start;
    const auto phase = [&r] (Phase p) { return ms (r.phases[static_cast<size_t> (p)]); };
    // one write: the host reads it as one line of its stderr
    char line[640];
    snprintf (
	line, sizeof (line),
	"{\"timing\":\"%s\",\"io\":%.3f,\"shader_text\":%.3f,\"glsl\":%.3f,\"gl_compile\":%.3f,\"gl_compile_first\":%.3f,"
	"\"gl_compile_repeat\":%.3f,\"texture\":%.3f,\"texture_finish\":%.3f,\"first_draw\":%.3f,\"%s\":%.3f,"
	"\"programs\":%zu,\"pairs\":%zu}\n",
	r.name, phase (Phase::Io), phase (Phase::ShaderText), phase (Phase::Glsl),
	phase (Phase::GlCompileFirst) + phase (Phase::GlCompileRepeat), phase (Phase::GlCompileFirst),
	phase (Phase::GlCompileRepeat), phase (Phase::Texture), phase (Phase::TextureFinish), phase (Phase::FirstDraw),
	r.total, ms (total), r.programs, r.pairs.size ()
    );
    std::fputs (line, stderr);
    std::fflush (stderr);
    t_record = this->m_previous;
    delete this->m_record;
}
} // namespace WallpaperEngine::Timing
