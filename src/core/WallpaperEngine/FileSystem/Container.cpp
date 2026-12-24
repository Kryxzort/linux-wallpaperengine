#include <map>
#include <memory>

#include "Container.h"
#include "WallpaperEngine/Health.h"
#include "WallpaperEngine/Timing.h"

#include "../../../common/WallpaperEngine/Logging/Log.h"
#include "Adapters/Directory.h"
#include "Adapters/Package.h"
#include "Adapters/Types.h"
#include "Adapters/Virtual.h"
#include "WallpaperEngine/Assets/AssetLoadException.h"

using namespace WallpaperEngine::FileSystem;
using namespace WallpaperEngine::FileSystem::Adapters;

bool WallpaperEngine::FileSystem::Adapters::equalsIgnoringCase (std::string_view a, std::string_view b) {
    if (a.size () != b.size ()) {
	return false;
    }

    for (size_t i = 0; i < a.size (); i++) {
	const auto lower = [] (char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char> (c - 'A' + 'a') : c; };

	if (lower (a [i]) != lower (b [i])) {
	    return false;
	}
    }

    return true;
}

/**
 * Normalizes a file path to get rid of relative stuff as most as possible
 * This is not a security measure but helps keep adapters that do not really have an actual filesystem
 * behind to trust the input data without much validation
 * @see https://en.cppreference.com/w/cpp/filesystem/path/lexically_normal
 */
std::filesystem::path normalize_path (const std::filesystem::path& input_path) {
    return input_path.lexically_normal ();
}

Container::Container () {
    // register all available factories
    this->m_factories.push_back (std::make_unique<VirtualFactory> ());
    this->m_factories.push_back (std::make_unique<PackageFactory> ());
    this->m_factories.push_back (std::make_unique<DirectoryFactory> ());

    this->m_vfs = std::make_shared<VirtualAdapter> ();
    this->m_mountpoints.emplace_back ("/", this->m_vfs);
}

ReadStreamSharedPtr Container::read (const std::filesystem::path& path) const {
    const Timing::Scope timing (Timing::Phase::Io);
    const auto [adapter, found] = this->resolve (path);

    ReadStreamSharedPtr result = adapter.open (found);

    if (result->fail ()) {
	throw std::runtime_error ("Failed to open file: " + found.string ());
    }

    return result;
}

std::string Container::readString (const std::filesystem::path& path) const {
    const Timing::Scope timing (Timing::Phase::Io);
    const auto stream = this->read (path);
    std::stringstream buffer;
    buffer << stream->rdbuf ();
    return buffer.str ();
}

std::filesystem::path Container::physicalPath (const std::filesystem::path& path) const {
    const auto [adapter, found] = this->resolve (path);

    return adapter.physicalPath (found);
}

AdapterSharedPtr Container::mount (const std::filesystem::path& path, const std::filesystem::path& mountPoint) {
    // check if any adapter can handle the path
    for (const auto& factory : this->m_factories) {
	if (factory->handlesMountpoint (path) == false) {
	    continue;
	}

	return this->m_mountpoints.emplace_back (mountPoint, factory->create (path)).second;
    }

    throw std::filesystem::filesystem_error (
	"The specified mount cannot be handled by any of the filesystem adapters", path, std::error_code ()
    );
}

VirtualAdapter& Container::getVFS () const { return *this->m_vfs; }

Adapter& Container::resolveAdapterForFile (const std::filesystem::path& path) const { return this->resolve (path).first; }

Adapter* Container::findAdapter (const std::string& normalized, bool ignoreCase, std::filesystem::path& found) const {
    for (const auto& [root, adapter] : this->m_mountpoints) {
	if (normalized.starts_with (root.string ()) == false) {
	    continue;
	}

	const auto relative = normalized.substr (root.string ().length ());

	if (ignoreCase == false) {
	    if (adapter->exists (relative) == false) {
		continue;
	    }

	    found = normalized;
	    return adapter.get ();
	}

	if (const auto match = adapter->findIgnoringCase (relative); match.has_value ()) {
	    // the same shape the exact lookup hands the adapter: the mountpoint's prefix + its own path
	    found = root.string () + match->string ();
	    return adapter.get ();
	}
    }

    return nullptr;
}

std::pair<Adapter&, std::filesystem::path> Container::resolve (const std::filesystem::path& path) const {
    if (WallpaperEngine::Health::enabled ()) {
	return this->resolveUncached (path);
    }
    std::lock_guard lock (this->m_resolvedLock);
    const std::pair<size_t, uint64_t> state { this->m_mountpoints.size (), this->m_vfs->generation };
    if (state != this->m_resolvedFor) {
	this->m_resolved.clear ();
	this->m_resolvedFor = state;
    }
    const auto key = path.string ();
    if (const auto it = this->m_resolved.find (key); it != this->m_resolved.end ()) {
	if (it->second.adapter == nullptr) {
	    throw std::filesystem::filesystem_error (
		"Cannot find requested file in any of the mountpoints", path, std::error_code ()
	    );
	}
	return { *it->second.adapter, it->second.path };
    }
    try {
	auto [adapter, found] = this->resolveUncached (path);
	this->m_resolved.emplace (key, Resolved { &adapter, found });
	return { adapter, found };
    } catch (const std::filesystem::filesystem_error&) {
	this->m_resolved.emplace (key, Resolved { nullptr, {} });
	throw;
    }
}

std::pair<Adapter&, std::filesystem::path> Container::resolveUncached (const std::filesystem::path& path) const {
    const auto normalized = normalize_path (path).string ();
    const bool rooted = normalized.starts_with ("/");
    std::filesystem::path found;

    // every mountpoint exactly before any of them ignoring case, so an exact file always wins
    for (const bool ignoreCase : { false, true }) {
	// as given, then relative to the root
	for (const bool addRoot : { false, true }) {
	    if (addRoot && rooted) {
		continue;
	    }

	    auto* adapter = this->findAdapter (addRoot ? "/" + normalized : normalized, ignoreCase, found);

	    if (adapter == nullptr) {
		continue;
	    }

	    if (ignoreCase == false) {
		// the path as requested, like before
		return { *adapter, normalized };
	    }

	    // requested without the leading "/": keep it that way
	    const auto corrected = addRoot ? found.string ().substr (1) : found.string ();

	    sLog.out ("Found ", normalized, " as ", corrected, " (case differs)");
	    WPENGINE_HEALTH ("compat", { { "what", "file found ignoring case" }, { "path", normalized } });

	    return { *adapter, corrected };
	}
    }

    throw std::filesystem::filesystem_error (
	"Cannot find requested file in any of the mountpoints", path, std::error_code ()
    );
}

void Container::registerAdapterFactory (FactoryUniquePtr factory) { this->m_factories.push_back (std::move (factory)); }