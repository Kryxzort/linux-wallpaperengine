#include "WallpaperEngine/Render/Objects/CGroup.h"
#include "WallpaperEngine/Render/Objects/CImage.h"
#include "WallpaperEngine/Render/Objects/CLightVolumes.h"
#include "WallpaperEngine/Render/Objects/CModel.h"
#include "WallpaperEngine/Render/Objects/CParticle.h"
#include "WallpaperEngine/Render/Objects/CSound.h"

#include "CScene.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string_view>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include "WallpaperEngine/Context.h"
#include "WallpaperEngine/Health.h"
#include "WallpaperEngine/Logging/Log.h"

#include "WallpaperEngine/Data/Model/Wallpaper.h"
#include "WallpaperEngine/Data/Model/Property.h"
#include "WallpaperEngine/Data/Model/Project.h"
#include "WallpaperEngine/Data/Parsers/ObjectParser.h"
#include "WallpaperEngine/Render/Objects/CText.h"
#include "WallpaperEngine/Scripting/ScriptEngine.h"

using namespace WallpaperEngine;
using namespace WallpaperEngine::Render;
using namespace WallpaperEngine::Data::Model;
using namespace WallpaperEngine::Data::Parsers;
using namespace WallpaperEngine::Render::Wallpapers;
using JSON = WallpaperEngine::Data::JSON::JSON;

CScene::CScene (const Wallpaper& wallpaper, RenderContext& context, AudioContext& audioContext, wp_mouse_input* input) :
    CWallpaper (wallpaper, context, audioContext, input) {
    // WPENGINE_PARTICLE_SEED: the same particles on every run (tests); else a random seed
    if (const char* env = std::getenv ("WPENGINE_PARTICLE_SEED"); env != nullptr && *env != '\0') {
	this->m_particleRng.seed (static_cast<std::mt19937::result_type> (std::strtoul (env, nullptr, 0)));
	this->m_cameraPathRng.seed (static_cast<std::mt19937::result_type> (std::strtoul (env, nullptr, 0)));
    } else {
	std::random_device device;
	this->m_particleRng.seed (device ());
	this->m_cameraPathRng.seed (device ());
    }
    // caller should check this, if not a std::bad_cast is good to throw
    auto scene = wallpaper.as<Scene> ();

    // setup scripting engine
    this->m_scriptEngine = std::make_unique<Scripting::ScriptEngine> (*this);
    // setup the scene camera
    this->m_camera = std::make_unique<Camera> (*this, scene->camera);

    float width = scene->camera.projection.width;
    float height = scene->camera.projection.height;

    // detect size if the orthogonal project is auto
    if (scene->camera.projection.isAuto) {
	glm::vec4 boundingBox = { 0.0f, 0.0f, 0.0f, 0.0f };

	for (const auto& object : scene->objects) {
	    if (!object->is<Image> ()) {
		continue;
	    }

	    const auto* image = object->as<Image> ();
	    if (!image->origin || !image->origin->value) {
		continue;
	    }

	    const glm::vec3 origin = image->origin->value->getVec3 ();
	    const glm::vec2 halfSize = (image->size * image->scale->value->getVec2 ()) / 2.0f;

	    // get the actual top-left corner
	    const glm::vec2 topLeftCorner = { glm::min (origin.x - halfSize.x, origin.x + halfSize.x),
					      glm::min (origin.y - halfSize.y, origin.y + halfSize.y) };
	    const glm::vec2 bottomRightCorner = { glm::max (origin.x - halfSize.x, origin.x + halfSize.x),
						  glm::max (origin.y - halfSize.y, origin.y + halfSize.y) };

	    boundingBox.x = glm::min (topLeftCorner.x, boundingBox.x);
	    boundingBox.y = glm::min (topLeftCorner.y, boundingBox.y);
	    boundingBox.z = glm::max (bottomRightCorner.x, boundingBox.z);
	    boundingBox.w = glm::max (bottomRightCorner.y, boundingBox.w);
	}

	width = boundingBox.z - boundingBox.x;
	height = boundingBox.w - boundingBox.y;
    }

    if (scene->camera.projection.isPerspective) {
	// a 3D scene: WE renders it at the output's size (GH 0x1401b3f70 takes the aspect from the render target's);
	// LWE renders the scene before it knows the output, so it takes a 1920x1080 target (scaled to the output)
	width = 1920.0f;
	height = 1080.0f;
	this->m_camera->setPerspectiveProjection (width, height);
    } else {
	// TODO: CONVERSION
	this->m_camera->setOrthogonalProjection (width, height);
    }
    // WE starts the smoothed parallax position at the centre (GH 0x1401b6c60), g_ParallaxPosition at 0.5 0.5
    this->m_parallaxPosition = { width / 2.0f, height / 2.0f };

    // an HDR scene renders into half float targets: WE's renderer flag 0x2000, set by its project classifier
    // (GH 0x14013f860) only when scene.json's general has `bloom` and `hdr` both literally true and the
    // "postprocessing" setting is "ultra" ("displayhdr" adds 0x4000). An hdr scene without bloom renders LDR in WE.
    // LWE has no quality setting: Ultra, unless WPENGINE_HDR=0 (as WE below Ultra, LDR)
    const char* hdrSetting = std::getenv ("WPENGINE_HDR");
    this->m_hdr = scene->camera.bloom.hdrGate
	&& !(hdrSetting != nullptr && std::string_view (hdrSetting) == "0");
    this->m_sceneFormat = this->m_hdr ? TextureFormat_RGBA16161616f : TextureFormat_ARGB8888;

    // setup framebuffers here as they're required for the scene setup
    this->setupFramebuffers ();

    // a 3D scene's models depth test against the scene's target
    if (this->m_camera->isPerspective ()) {
	this->getFBO ()->attachDepthBuffer ();
    }

    const uint32_t sceneWidth = this->m_camera->getWidth ();
    const uint32_t sceneHeight = this->m_camera->getHeight ();
    // the passes built below point at it: the scene's own size until a host hints its screen
    this->updateTexelSize ();

    // WE's shadow atlas starts at 2 x 2 (GH 0x1401bf270 creates it so, and recreates it bigger when the shadow
    // lights' tiles don't fit) and is a depth texture the lit materials sample by comparison. It was a scene-sized
    // RGBA8 target nothing drew. The light cookie a material reads (_alias_lightCookie, generic4's g_Texture7) is the
    // scene's cookie (getLightCookie, bound per pass), else this 1 x 1 placeholder
    this->m_shadowAtlas = this->create ("_rt_shadowAtlas", TextureFormat_ARGB8888, TextureFlags_ClampUVs, 1.0, { 2, 2 }, { 2, 2 });
    this->m_shadowAtlas->makeShadowAtlas ();
    this->_rt_shadowAtlas = this->m_shadowAtlas;
    this->create ("_alias_lightCookie", TextureFormat_ARGB8888, TextureFlags_ClampUVs, 1.0, { 1, 1 }, { 1, 1 });

    // what the lights ask of the models' materials (decided before they're built): the shadow atlas when one casts a
    // shadow (castshadow on a point or spot light; a directional light's cascades aren't done), the cookie of the
    // spots with usecookie (WE keeps the last one's, GH 0x1401bf270 → scene+0x1310), the directional count
    for (const auto& object : scene->objects) {
	if (!object->is<Light> ()) {
	    continue;
	}
	const auto& light = *object->as<Light> ();
	const bool pointOrSpot = light.kind == LightData::Kind::Point || light.kind == LightData::Kind::Spot;
	if (pointOrSpot && light.castShadow != nullptr && light.castShadow->value->getBool ()) {
	    this->m_castsShadows = true;
	}
	if (light.kind == LightData::Kind::Directional) {
	    this->m_directionalCount = std::min (this->m_directionalCount + 1, SceneLights::MaxDirectional);
	}
	if (light.kind == LightData::Kind::Spot && light.useCookie != nullptr && light.useCookie->value->getBool ()) {
	    try {
		this->m_lightCookie = this->getContext ().resolveTexture (light.cookie);
	    } catch (const std::exception& ex) {
		sLog.error ("Cannot load light cookie ", light.cookie, ": ", ex.what ());
		WPENGINE_HEALTH ("missing_asset", { { "kind", "texture" }, { "path", light.cookie }, { "message", WallpaperEngine::Health::brief (ex.what ()) } });
	    }
	}
    }

    // set clear color
    const glm::vec3 clearColor = scene->colors.clear->value->getVec3 ();

    glClearColor (clearColor.r, clearColor.g, clearColor.b, 1.0f);

    // create all objects based off their dependencies
    for (const auto& object : scene->objects) {
	this->createObject (*object);
    }

    // copy over objects by render order
    for (const auto& object : scene->objects) {
	this->addObjectToRenderOrder (*object);
    }

    // the layers scripts see (thisScene.getLayer (index), enumerateLayers, sortLayer): the scene's objects in order
    for (const auto& object : scene->objects) {
	if (const auto it = this->m_objects.find (object->id); it != this->m_objects.end ()) {
	    this->m_layers.push_back (it->second);
	}
    }

    this->setupBloom (*scene, sceneWidth, sceneHeight);

    // the volumetric lights (castvolumetrics), drawn after the objects
    this->m_lightVolumes = Objects::CLightVolumes::create (*this);

    if (WallpaperEngine::Health::enabled ()) {
	this->reportHealthBuild ();
    }
}

namespace {
const char* healthType (const Object& object) {
    if (object.is<Text> ()) {
	return "text";
    }
    if (object.is<Image> ()) {
	return object.as<Image> ()->model != nullptr && object.as<Image> ()->model->passthrough ? "compose" : "image";
    }
    if (object.is<Sound> ()) {
	return "sound";
    }
    if (object.is<Particle> ()) {
	return "particle";
    }
    if (object.is<MeshObject> ()) {
	return "model";
    }
    if (object.is<Light> ()) {
	return "light";
    }
    if (object.cameraZoom != nullptr) {
	return "camera";
    }
    return "group";
}

bool healthFinite (const glm::vec3& v) { return std::isfinite (v.x) && std::isfinite (v.y) && std::isfinite (v.z); }
} // namespace

void CScene::reportHealthBuild () const {
    const auto& scene = this->getScene ();
    const float width = static_cast<float> (this->getWidth ());
    const float height = static_cast<float> (this->getHeight ());

    WallpaperEngine::Health::report (
	"scene", { { "width", this->getWidth () }, { "height", this->getHeight () }, { "objects", scene.objects.size () },
		   { "built", this->m_objects.size () - (this->m_bloomObject != nullptr ? 1 : 0) },
		   { "perspective", this->m_camera->isPerspective () }, { "hdr", this->m_hdr } }
    );

    for (const auto& object : scene.objects) {
	const bool built = this->m_objects.contains (object->id);
	nlohmann::json record = { { "object", object->id }, { "object_name", object->name },
				  { "type", healthType (*object) }, { "built", built } };
	if (object->parent.has_value ()) {
	    record["parent"] = *object->parent;
	}
	if (object->is<Image> ()) {
	    const auto* image = object->as<Image> ();
	    record["visible"] = image->visible->value->getBool ();
	    record["alpha"] = image->alpha->value->getFloat ();
	    record["effects"] = image->effects.size ();
	} else if (object->groupVisible != nullptr) {
	    record["visible"] = object->groupVisible->value->getBool ();
	}
	record["effectively_visible"] = this->isEffectivelyVisible (*object);

	// a layer that wasn't built: where it would have been, from the scene data (its size × scale about its origin,
	// parents included, unrotated) — how much of the picture it takes with it
	if (!built && object->is<Image> ()) {
	    const auto* image = object->as<Image> ();
	    const CObject probe (const_cast<CScene&> (*this), *object);
	    const auto transform = probe.resolveTransform (*object);
	    glm::vec2 size = image->size;
	    if ((size.x == 0.0f || size.y == 0.0f) && image->model != nullptr && image->model->width.has_value ()
		&& image->model->height.has_value ()) {
		size = { static_cast<float> (*image->model->width), static_cast<float> (*image->model->height) };
	    }
	    glm::vec4 box;
	    if (image->model != nullptr && (image->model->fullscreen || image->model->passthrough)) {
		box = { 0.0f, 0.0f, width, height };
	    } else {
		const glm::vec2 half = glm::abs (size * glm::vec2 (transform.scale)) / 2.0f;
		// WE's world is y up: the canvas row is height − y
		box = { transform.origin.x - half.x, height - transform.origin.y - half.y, transform.origin.x + half.x,
			height - transform.origin.y + half.y };
	    }
	    const float onW = std::max (0.0f, std::min (box.z, width) - std::max (box.x, 0.0f));
	    const float onH = std::max (0.0f, std::min (box.w, height) - std::max (box.y, 0.0f));
	    record["estimated_bbox"] = { box.x, box.y, box.z, box.w };
	    record["estimated_on_canvas_px"] = std::isfinite (onW * onH) ? onW * onH : 0.0f;
	}
	WallpaperEngine::Health::report ("object", record);
    }
}

void CScene::reportHealthLayers (int frame) const {
    const float width = static_cast<float> (this->getWidth ());
    const float height = static_cast<float> (this->getHeight ());

    for (const auto& [id, cur] : this->m_objects) {
	if (cur == this->m_bloomObject) {
	    continue;
	}
	const Object& object = cur->getObject ();
	nlohmann::json record;

	if (cur->is<Objects::CImage> ()) {
	    record = cur->as<Objects::CImage> ()->healthLayer ();
	} else if (cur->is<Objects::CParticle> () || cur->is<Objects::CModel> ()) {
	    const auto transform = cur->resolveTransform (object);
	    const bool finite = healthFinite (transform.origin) && healthFinite (transform.scale) && std::isfinite (transform.angle);
	    record = { { "finite", finite } };
	    if (!this->m_camera->isPerspective ()) {
		// a 2D scene: where the system's origin is on the canvas (y down)
		const float x = transform.origin.x, y = height - transform.origin.y;
		record["origin_px"] = { x, y };
		record["origin_on_canvas"] = x >= 0.0f && x <= width && y >= 0.0f && y <= height;
	    }
	} else {
	    continue;
	}
	record["object"] = id;
	record["object_name"] = object.name;
	record["type"] = healthType (object);
	record["frame"] = frame;
	record["effectively_visible"] = this->isEffectivelyVisible (object);
	record["drawn_by"] = this->drawingOwnerOf (object).has_value () ? nlohmann::json (*this->drawingOwnerOf (object)) : nlohmann::json ("scene");
	WallpaperEngine::Health::report ("layers", record);
    }
}

void CScene::setupBloom (const Scene& scene, const uint32_t sceneWidth, const uint32_t sceneHeight) {
    if (this->m_hdr) {
	// the HDR chain's targets: one per level while the smaller side still halves to ≥ 1, at most 8, RGB161616f
	// (GH 0x1401af5b0), named "_rt_" + (2 << level) + "FrameBuffer"
	int available = 0;
	for (int level = 0; level < 8; level++) {
	    const uint32_t divisor = 2u << level;

	    if (std::min (sceneWidth, sceneHeight) / divisor < 1) {
		break;
	    }

	    this->m_hdrTargets.push_back (this->create (
		"_rt_" + std::to_string (divisor) + "FrameBuffer", TextureFormat_RGB161616f, TextureFlags_ClampUVs, 1.0,
		{ sceneWidth / divisor, sceneHeight / divisor }, { sceneWidth / divisor, sceneHeight / divisor }
	    ));
	    available++;
	}

	// the levels that run: bloomhdriterations, at most the targets there are, at least 1 (GH 0x1401b42b0)
	this->m_hdrLevels = std::max (1, std::min (scene.camera.bloom.hdrIterations->value->getInt (), available));
	this->m_hdrSize = { static_cast<float> (sceneWidth), static_cast<float> (sceneHeight) };
    }

    // the LDR chain's targets (WE makes them only below HDR, GH 0x1401af5b0)
    if (!this->m_hdr) {
	this->_rt_4FrameBuffer = this->create (
	    "_rt_4FrameBuffer", TextureFormat_ARGB8888, TextureFlags_ClampUVs, 1.0,
	    { sceneWidth / 4, sceneHeight / 4 }, { sceneWidth / 4, sceneHeight / 4 }
	);
	this->_rt_8FrameBuffer = this->create (
	    "_rt_8FrameBuffer", TextureFormat_ARGB8888, TextureFlags_ClampUVs, 1.0,
	    { sceneWidth / 8, sceneHeight / 8 }, { sceneWidth / 8, sceneHeight / 8 }
	);
	this->_rt_Bloom = this->create (
	    "_rt_Bloom", TextureFormat_ARGB8888, TextureFlags_ClampUVs, 1.0, { sceneWidth / 8, sceneHeight / 8 },
	    { sceneWidth / 8, sceneHeight / 8 }
	);
    }

    //
    // Had to get a little creative with the effects to achieve the same bloom effect without any custom code
    // this custom image loads some effect files from the virtual container to achieve the same bloom effect
    // this approach requires of two extra draw calls due to the way the effect works in official WPE
    // (it renders directly to the screen, whereas here we never do that from a scene)
    //

    const auto bloomOrigin = glm::vec3 { sceneWidth / 2, sceneHeight / 2, 0.0f };
    const auto bloomSize = glm::vec2 { sceneWidth, sceneHeight };

    // the bloom passes' constants follow general.bloomstrength/bloomthreshold/bloomtint live (GH 0x1401b42b0 re-applies
    // them to the materials; they were literals taken at load) — connected to the scene's values below
    const glm::vec3 tint = this->getScene ().camera.bloom.tint->value->getVec3 ();
    const JSON constants = {
	{ "bloomstrength", this->getScene ().camera.bloom.strength->value->getFloat () },
	{ "bloomthreshold", this->getScene ().camera.bloom.threshold->value->getFloat () },
	{ "bloomtint", std::to_string (tint.x) + " " + std::to_string (tint.y) + " " + std::to_string (tint.z) },
    };
    // the HDR chain takes no pass constants: CScene feeds its uniforms (updateHDRBloom)
    const JSON effect = this->m_hdr
	? JSON { { "file", "effects/wpenginelinux/bloomhdr" + std::to_string (this->m_hdrLevels) + ".json" },
		 { "id", 15242000 },
		 { "name", "" } }
	: JSON { { "file", "effects/wpenginelinux/bloomeffect.json" },
		 { "id", 15242000 },
		 { "name", "" },
		 { "passes",
		   JSON::array (
		       { { { "constantshadervalues", constants } },
			 { { "constantshadervalues", constants } },
			 { { "constantshadervalues", constants } } }
		   ) } };
    const JSON bloom
	= { { "image", "models/wpenginelinux.json" },
	    { "name", "bloomimagewpenginelinux" },
	    { "visible", true },
	    { "scale", "1.0 1.0 1.0" },
	    { "angles", "0.0 0.0 0.0" },
	    { "origin",
	      std::to_string (bloomOrigin.x) + " " + std::to_string (bloomOrigin.y) + " "
		  + std::to_string (bloomOrigin.z) },
	    { "size", std::to_string (bloomSize.x) + " " + std::to_string (bloomSize.y) },
	    { "id", -1 },
	    { "effects", JSON::array ({ effect }) } };

    // the image for the bloom passes, built when bloom is on or a user property can turn it on: `bloom` is read every
    // frame (renderFrame). A scene whose bloom is a plain false never builds it (nor needs WE's bloom materials)
    const auto& bloomEnabled = scene.camera.bloom.enabled;
    const auto& bloomCamera = scene.camera.bloom;
    const bool bloomScripted = bloomEnabled->value->getScriptSource ().has_value ();
    if (bloomEnabled->value->getBool () || bloomEnabled->property != nullptr || bloomScripted) {
	try {
	    this->m_bloomObjectData = ObjectParser::parse (bloom, scene.project);

	    if (this->m_bloomObjectData->is<Image> ()) {
		for (const auto& effect : this->m_bloomObjectData->as<Image> ()->effects) {
		    for (const auto& pass : effect->passOverrides) {
			const std::pair<const char*, DynamicValue*> live[] = {
			    { "bloomstrength", this->getScene ().camera.bloom.strength->value.get () },
			    { "bloomthreshold", this->getScene ().camera.bloom.threshold->value.get () },
			    { "bloomtint", this->getScene ().camera.bloom.tint->value.get () },
			};

			for (const auto& [name, source] : live) {
			    if (const auto constant = pass->constants.find (name); constant != pass->constants.end ()) {
				constant->second->value->connect (source);
			    }
			}
		    }
		}
	    }

	    this->m_bloomObject = this->createObject (*this->m_bloomObjectData);

	    if (this->m_hdr && this->m_bloomObject != nullptr && this->m_bloomObject->is<Objects::CImage> ()) {
		this->connectHDRBloom (*this->m_bloomObject->as<Objects::CImage> ());
	    }
	} catch (const std::exception& e) {
	    sLog.error ("Cannot build the bloom passes, the scene renders without bloom: ", e.what ());
	    WPENGINE_HEALTH ("effect_dropped", { { "object", -1 }, { "object_name", "bloom" }, { "reason", WallpaperEngine::Health::brief (e.what ()) }, { "takes_layer", false } });
	    this->m_bloomObject = nullptr;
	}

	if (this->m_bloomObject != nullptr) {
	    this->m_objectsByRenderOrder.push_back (this->m_bloomObject);

	    // scripts on general's bloom values (e.g. a hover toggling bloom) run like a layer property's, with
	    // thisLayer = the bloom image
	    if (auto* owner = this->m_bloomObject->asOrNull<Scripting::ScriptableObject> ()) {
		const std::pair<const char*, DynamicValue*> scripted[] = {
		    { "general_bloom", bloomCamera.enabled->value.get () },
		    { "general_bloomstrength", bloomCamera.strength->value.get () },
		    { "general_bloomthreshold", bloomCamera.threshold->value.get () },
		};

		for (const auto& [key, value] : scripted) {
		    this->m_scriptEngine->queueScript (key, *value, *owner);
		}
	    }
	}
    }
}

void CScene::connectHDRBloom (Objects::CImage& image) {
    // the image's passes: its base copy, the downsamples (levels 0 … n − 1), the upsamples (n − 1 … 1), the combine
    const auto& passes = image.getPasses ();
    const int n = this->m_hdrLevels;

    if (passes.size () != static_cast<size_t> (2 * n + 1)) {
	sLog.error ("The HDR bloom image has ", passes.size (), " passes, not ", 2 * n + 1, ": its inputs aren't fed");
	return;
    }

    // g_RenderVar0 = the four taps' offsets (x, y) and (z, w) about the pixel, (1, 1, −1, −1) · 2^level / the scene
    // size: one source texel when going down, half of one going up (GH 0x1401b3b10)
    const auto taps = [this] (float scale) {
	auto offsets = std::make_unique<glm::vec4> (
	    scale / this->m_hdrSize.x, scale / this->m_hdrSize.y, -scale / this->m_hdrSize.x, -scale / this->m_hdrSize.y
	);
	const glm::vec4* at = offsets.get ();
	this->m_hdrRenderVars.push_back (std::move (offsets));
	return at;
    };

    for (int level = 0; level < n; level++) {
	auto* pass = passes[1 + level];
	pass->addUniform ("g_RenderVar0", taps (static_cast<float> (1 << level)));

	if (level == 0) {
	    pass->addUniform ("g_BloomStrength", &this->m_hdrStrength);
	    pass->addUniform ("g_BloomBlendParams", &this->m_hdrBlend);
	    pass->addUniform ("g_BloomTint", &this->m_hdrTint);
	}
    }

    for (int up = n - 1; up > 0; up--) {
	auto* pass = passes[1 + n + (n - 1 - up)];
	pass->addUniform ("g_RenderVar0", taps (static_cast<float> (2 << (up - 1))));
	pass->addUniform ("g_BloomScatter", &this->m_hdrScatter);
    }

    this->updateHDRBloom ();
}

void CScene::updateHDRBloom () {
    // GH 0x1401b42b0 (re-run when general's values change): the strength over (scatter^(max (n, 2) − 2) + 1), the
    // soft knee from the threshold and feather, the tint, the upsamples' scatter
    const auto& bloom = this->getScene ().camera.bloom;
    const float scatter = bloom.hdrScatter->value->getFloat ();
    const float threshold = bloom.hdrThreshold->value->getFloat ();
    const float knee = threshold * bloom.hdrFeather->value->getFloat ();

    this->m_hdrStrength = bloom.hdrStrength->value->getFloat ()
	/ (std::pow (scatter, static_cast<float> (std::max (this->m_hdrLevels, 2) - 2)) + 1.0f);
    this->m_hdrBlend = { threshold, threshold - knee, knee + knee, 0.25f / (knee + 0.00001f) };
    this->m_hdrTint = bloom.tint->value->getVec3 ();
    this->m_hdrScatter = scatter;
}

bool CScene::rendersHDR () const { return this->m_hdr; }

CScene::~CScene () {
    // destroy () before the objects go ("called just before the object it belongs to gets destroyed")
    if (this->m_scriptEngine != nullptr) {
	this->m_scriptEngine->dispatchEvent ("destroy", JS_UNDEFINED);
    }

    // bloom object is in the objects list, so no need to explicitly delete it
    this->m_bloomObject = nullptr;
    this->m_lightVolumes.reset ();

    for (const auto& val : this->m_objects | std::views::values) {
	delete val;
    }

    this->m_objectsByRenderOrder.clear ();
    this->m_objects.clear ();

    if (this->m_backgroundProgram != 0) {
	glDeleteProgram (this->m_backgroundProgram);
	glDeleteVertexArrays (1, &this->m_backgroundVao);
    }
}

Render::CObject* CScene::createObject (const Object& object) {
    Render::CObject* renderObject = nullptr;

    // ensure the item is not loaded already
    if (const auto current = this->m_objects.find (object.id); current != this->m_objects.end ()) {
	return current->second;
    }

    // two layers that mask each other, or a layer that depends on its own child: the one being built already is built
    // once, by the call further out (WE only marks the ids `dependencies` names, GH 0x1401736b0; it follows none).
    // Guard: host_api_test dependency_cycle_builds_each_layer_once
    if (!this->m_objectsInProgress.insert (object.id).second) {
	return nullptr;
    }

    // check dependencies too!
    for (const auto& cur : object.dependencies) {
	// self-dependency is a possibility...
	if (cur == object.id) {
	    continue;
	}

	const auto dep
	    = std::ranges::find_if (this->getScene ().objects, [&cur] (const auto& o) { return o->id == cur; });

	if (dep != this->getScene ().objects.end ()) {
	    this->createObject (**dep);
	}
    }

    // check if the item has any parent and also create it first
    if (object.parent.has_value ()) {
	int parentId = object.parent.value ();

	const auto dep = std::ranges::find_if (this->getScene ().objects, [&parentId] (const auto& o) {
	    return o->id == parentId;
	});

	if (dep == this->getScene ().objects.end ()) {
	    sLog.exception ("Cannot find parent ", parentId, " for object ", object.id);
	}

	this->createObject (**dep);
    }

    renderObject = this->dispatchObjectType (object);

    if (renderObject != nullptr) {
	this->m_objects.emplace (renderObject->getId (), renderObject);
    }

    this->m_objectsInProgress.erase (object.id);
    return renderObject;
}

Render::CObject* CScene::dispatchObjectType (const Object& object) {
    Render::CObject* renderObject = nullptr;
    // WPENGINE_HEALTH: what fails while this object builds (its textures, shaders, fonts) names it
    const WallpaperEngine::Health::Scope healthObject ("object", object.id);
    const WallpaperEngine::Health::Scope healthName ("object_name", object.name);

    // a text object is an image layer too (WE's text class extends its image class): test it first
    if (object.is<Text> ()) {
	renderObject = new Objects::CText (*this, *object.as<Text> ());
    } else if (object.is<Image> ()) {
	renderObject = new Objects::CImage (*this, *object.as<Image> ());
    } else if (object.is<Sound> ()) {
	renderObject = new Objects::CSound (*this, *object.as<Sound> ());
    } else if (object.is<Particle> ()) {
	const auto& particleData = *object.as<Particle> ();

	if (this->getContext ().getContext ().config.disableParticles) {
	    sLog.debug ("Ignoring particle system (disabled in settings): ", particleData.name);
	    return nullptr;
	}

	if (particleData.material == nullptr || particleData.material->material == nullptr) {
	    sLog.error ("Ignoring particle system without a material: ", particleData.name);
	    WPENGINE_HEALTH ("dropped", { { "object", object.id }, { "object_name", object.name }, { "reason", "particle system without a material" } });
	    return nullptr;
	}

	renderObject = new Objects::CParticle (*this, particleData);
    } else if (object.is<MeshObject> ()) {
	renderObject = new Objects::CModel (*this, *object.as<MeshObject> ());
    } else if (object.cameraZoom != nullptr) {
	// a camera object: nothing to draw, CScene::updateCamera reads its data
	renderObject = new Objects::CGroup (*this, object);
    } else {
	// a group (or a type LWE doesn't draw): nothing to draw, but a layer to scripts
	renderObject = new Objects::CGroup (*this, object);
    }

    try {
	renderObject->setup ();
    } catch (const std::exception& e) {
	sLog.error ("Failed to setup object ", object.id, ": ", e.what ());
	WPENGINE_HEALTH ("dropped", { { "object", object.id }, { "object_name", object.name }, { "reason", WallpaperEngine::Health::brief (e.what ()) } });
	delete renderObject;
	renderObject = nullptr;
    }

    if (renderObject != nullptr && renderObject->is<Objects::CSound> ()) {
	this->m_sounds.push_back (renderObject->as<Objects::CSound> ());
    }

    return renderObject;
}

void CScene::addObjectToRenderOrder (const Object& object) {
    const auto obj = this->m_objects.find (object.id);

    // ignores not created objects like particle systems, and one whose dependencies lead back to it (createObject)
    if (obj == this->m_objects.end () || !this->m_objectsInProgress.insert (object.id).second) {
	return;
    }

    // take into account any dependency first
    for (const auto& dep : object.dependencies) {
	// self-dependency is possible
	if (dep == object.id) {
	    continue;
	}

	// add the dependency to the list if it's created
	auto depIt = std::ranges::find_if (this->getScene ().objects, [&dep] (const auto& o) { return o->id == dep; });

	if (depIt != this->getScene ().objects.end ()) {
	    this->addObjectToRenderOrder (**depIt);
	} else {
	    sLog.error ("Cannot find dependency ", dep, " for object ", object.id);
	}
    }

    // ensure we're added only once to the render list
    const auto renderIt = std::ranges::find_if (this->m_objectsByRenderOrder, [&object] (const auto& o) {
	return o->getId () == object.id;
    });

    if (renderIt == this->m_objectsByRenderOrder.end ()) {
	this->m_objectsByRenderOrder.emplace_back (obj->second);
    }

    this->m_objectsInProgress.erase (object.id);
}

Scripting::ScriptEngine& CScene::getScriptEngine () const { return *this->m_scriptEngine; }

glm::vec2 CScene::getScreenSize () const {
    if (this->m_screenSize.x > 0 && this->m_screenSize.y > 0) {
	return this->m_screenSize;
    }
    return { this->getWidth (), this->getHeight () };
}

void CScene::setScreenSize (int width, int height) {
    if (width <= 0 || height <= 0) {
	return;
    }
    const glm::vec2 before = this->getScreenSize ();
    this->m_screenSize = { width, height };
    this->updateTexelSize ();
    if (before != this->getScreenSize ()) {
	this->getScriptEngine ().notifyResizeScreen (this->getScreenSize ());
    }
}

void CScene::updateTexelSize () {
    const glm::vec2 screen = glm::max (this->getScreenSize (), glm::vec2 (1.0f));
    this->m_texelSize = 1.0f / screen;
    this->m_texelSizeHalf = 0.5f / screen;
    this->m_screen = { screen.x, screen.y, screen.x / screen.y };
}

const glm::vec2* CScene::getTexelSize () const { return &this->m_texelSize; }

const glm::vec2* CScene::getTexelSizeHalf () const { return &this->m_texelSizeHalf; }

const glm::vec3* CScene::getScreen () const { return &this->m_screen; }

glm::vec2 CScene::getCursorScreenPosition () const {
    const glm::vec2 scene (this->getWidth (), this->getHeight ());
    const glm::vec2 screen = this->getScreenSize ();
    const glm::vec2 pointer = *this->getMousePositionNormalized () * scene;
    if (scene.x <= 0.0f || scene.y <= 0.0f) {
	return pointer;
    }
    const float cover = std::max (screen.x / scene.x, screen.y / scene.y);
    return (pointer - scene * 0.5f) * cover + screen * 0.5f;
}

void CScene::advanceAnimations () {
    auto& animated = const_cast<Data::Model::Scene&> (this->getScene ()).animatedValues;
    const float dt = std::max (
	0.0f, this->getContext ().getContext ().renderTime - this->getContext ().getContext ().renderTimeLast
    );

    std::erase_if (animated, [] (const Data::Model::AnimatedValue& cur) { return cur.alive && !*cur.alive; });

    // the timelines that follow a parent's (`options.parent`) after the parents, so they read this frame's time
    for (const bool children : { false, true }) {
	for (const auto& [value, alive] : animated) {
	    const auto& animation = value->getAnimation ();

	    if (animation == nullptr || animation->hasParent () != children) {
		continue;
	    }

	    animation->advance (dt);
	    animation->apply (*value);

	    // the events it passed reach the property's script (animationEvent)
	    if (auto fired = animation->takeFiredEvents (); !fired.empty ()) {
		this->m_scriptEngine->animationEvents (*value, fired);
	    }
	}
    }
}
Camera& CScene::getCamera () const { return *this->m_camera; }

void CScene::renderFrame () {
    // ensure the virtual mouse position is up to date
    this->updateMouse ();
    // the camera: shake, zoom and the mouse parallax
    this->updateCamera ();

    // keyframe animations first, so a property script's update(value) sees this frame's animated value
    this->advanceAnimations ();
    // run a tick in the javascript logic
    this->getScriptEngine ().tick ();

    // the cursor's events for the scripts (after their tick: their init has run)
    this->updateCursorEvents ();

    // advance the sound objects' playlists (next file, `random`'s silence) on the host's clock
    const double soundDt = std::max (
	0.0,
	static_cast<double> (this->getContext ().getContext ().renderTime - this->getContext ().getContext ().renderTimeLast)
    );

    for (auto* sound : this->m_sounds) {
	sound->tick (soundDt);
    }

    // texture animations a script took off the shared clock (ITextureAnimation) run on their own
    for (const auto& cur : this->m_objectsByRenderOrder) {
	if (cur->is<Objects::CImage> ()) {
	    cur->as<Objects::CImage> ()->advanceTextureAnimation (soundDt);
	}
    }

    // update main textures for images
    for (const auto& cur : this->m_objectsByRenderOrder) {
	if (!cur->is<Objects::CImage> ()) {
	    continue;
	}

	const Objects::CImage* image = cur->as<Objects::CImage> ();

#if !NDEBUG
	const std::string message = "Updating texture " + image->getImage ().model->filename;

	glPushDebugGroup (GL_DEBUG_SOURCE_APPLICATION, 0, -1, message.c_str ());
#endif

	image->getTexture ()->update ();

#if !NDEBUG
	glPopDebugGroup ();
#endif
    }

    // bind the vertex array
    glBindVertexArray (this->m_vaoBuffer);

    // a 3D scene's lights for this frame (the models' shading reads them), and the shadow pass into the atlas
    if (this->m_camera->isPerspective ()) {
	this->updateLights ();
	this->renderShadows ();
    }

    // use the scene's framebuffer by default
    glBindFramebuffer (GL_FRAMEBUFFER, this->getWallpaperFramebuffer ());
    // ensure we render over the whole framebuffer
    glViewport (0, 0, this->m_sceneFBO->getRealWidth (), this->m_sceneFBO->getRealHeight ());

    // the last frame's last pass left alpha masked: the clear sets the scene's alpha (opaque) every frame, as a compose
    // layer's background copy and a blend mode's output alpha read it
    glColorMask (true, true, true, true);
    // (a pass leaves depth writes off: the clear needs them)
    glDepthMask (GL_TRUE);
    // the clear colour every frame: a video texture's player may leave its own behind, and a script may change it
    // (IScene.clearcolor)
    const glm::vec3 clearColor = this->getScene ().colors.clear->value->getVec3 ();
    glClearColor (clearColor.r, clearColor.g, clearColor.b, 1.0f);
    glClear (GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    // a text layer's script runs as it renders. Under transparentsorting the draw order isn't the scene's: the text
    // scripts run first, in the scene's object order (3509243656's `userset` reads shared.xntime, which its `time`
    // layer sets: listed first, drawn later). Inferred: WE runs a text's script in its update, not in the renderer's
    // sorted passes
    if (this->m_camera->isPerspective () && this->getScene ().transparentSorting) {
	const std::vector<CObject*> objects = this->m_objectsByRenderOrder;
	for (auto* cur : objects) {
	    if (!this->m_destroyed.empty () && std::ranges::find (this->m_destroyed, cur) != this->m_destroyed.end ()) {
		continue;
	    }
	    if (cur->is<Objects::CText> ()) {
		cur->as<Objects::CText> ()->tickScript ();
	    }
	}
    }

    // a copy: a text layer's script runs as it renders, and may create, destroy or sort layers
    const std::vector<DrawEntry> order = this->drawOrder ();
    for (const auto& [cur, pass] : order) {
	this->m_drawPass = pass;
	if (!this->m_destroyed.empty () && std::ranges::find (this->m_destroyed, cur) != this->m_destroyed.end ()) {
	    continue;
	}
	const auto& debug = this->getContext ().getContext ().config;
	if (debug.objectFilter.has_value () && cur->getId () != debug.objectFilter.value ()) {
	    continue;
	}
	if (std::ranges::find (debug.skipObjects, cur->getId ()) != debug.skipObjects.end ()) {
	    continue;
	}
	if (cur == this->m_bloomObject && !this->getScene ().camera.bloom.enabled->value->getBool ()) {
	    continue;
	}
	if (cur == this->m_bloomObject && this->m_hdr) {
	    this->updateHDRBloom ();
	}
	// a compose layer draws its subtree into itself (renderComposed)
	if (this->drawingOwnerOf (cur->getObject ()).has_value ()) {
	    continue;
	}

	cur->render ();
    }
    this->m_drawPass = DrawPass::All;

    // WE's volumetrics pass (GH 0x1401c56e0) over what was drawn. Inferred: where WE runs it in the frame wasn't traced
    // (it's reached through a vtable); here after the objects, before the fade
    if (this->m_lightVolumes != nullptr) {
	this->m_lightVolumes->render ();
	glBindFramebuffer (GL_FRAMEBUFFER, this->getWallpaperFramebuffer ());
	glViewport (0, 0, this->m_sceneFBO->getRealWidth (), this->m_sceneFBO->getRealHeight ());
    }

    this->renderFade ();

    if (WallpaperEngine::Health::enabled ()) {
	this->m_healthFrames++;
	if (this->m_healthFrames == 1 || this->m_healthFrames == 31) {
	    this->reportHealthLayers (this->m_healthFrames);
	}
    }
}

void CScene::updateMouse () {
    // update virtual mouse position first
    // TODO: BETTER NAME THIS AND CHECK LOGIC
    const glm::dvec2 position = this->getLiveMousePosition ();

    // roll over the position to the last
    this->m_mousePositionLast = this->m_mousePosition;

    // position is already inside the background, convert it to viewport space
    this->m_mousePosition.x = position.x / this->getWidth ();
    this->m_mousePosition.y = position.y / this->getHeight ();
    // input.cursorScreenPosition read this, never written (always 0 0)
    this->m_mousePositionNormalized = this->m_mousePosition;

    // a jump (the pointer entered the output, or came back from behind a window: WE, polling GetCursorPos, saw it move
    // there) is no move: g_PointerPositionLast is where it landed, so cursorripple strokes no line along it
    if (this->takePointerJump ()) {
	this->m_mousePositionLast = this->m_mousePosition;
	this->m_pointerJumps++;
    }

    // the left button: held → xy 1; the frame it went down → z 1 (WE's flags at ctx+0xa4: bit 0 down, bit 1 already
    // seen, so z marks the press)
    const wp_mouse_input* handler = this->getMouseInputHandler ();
    const bool down = handler != nullptr && handler->is_pressed != nullptr
	&& (handler->is_pressed (handler->user_parameter, WP_MOUSE_INPUT_BUTTON_LEFT) & WP_MOUSE_INPUT_BUTTON_LEFT) != 0;

    this->m_pointerState = glm::vec4 (
	down ? 1.0f : 0.0f, down ? 1.0f : 0.0f, down && !this->m_pointerWasDown ? 1.0f : 0.0f, 0.0f
    );
    this->m_pointerWasDown = down;
}

void CScene::updateCursorEvents () {
    auto& scripts = this->getScriptEngine ();
    const auto& layers = scripts.cursorLayers ();

    if (layers.empty () || this->getMouseInputHandler () == nullptr) {
	return;
    }

    // WE's world: x right, y up, scene pixels (the host's pointer is y down)
    const glm::vec2 world (
	this->m_mousePosition.x * static_cast<float> (this->getWidth ()),
	(1.0f - this->m_mousePosition.y) * static_cast<float> (this->getHeight ())
    );
    std::vector<Scripting::ScriptEngine::CursorHit> hits;

    // every solid layer under the cursor gets enter/leave/move, shown or hidden (a trigger layer that hides itself on
    // cursorEnter must not get cursorLeave the next frame); presses and clicks go to the shown ones (cursorFrame)
    for (auto* object : layers) {
	if (!object->isSolid ()) {
	    continue;
	}
	glm::vec2 local {};
	if (const auto* image = object->asOrNull<Objects::CImage> (); image != nullptr && image->hitTest (world, local)) {
	    hits.push_back (
		{ .object = object, .local = local, .visible = this->isEffectivelyVisible (object->getObject ()) }
	    );
	}
    }

    scripts.cursorFrame (hits, world, this->m_pointerState.x > 0.5f);
}

const glm::vec4* CScene::getPointerState () const { return &this->m_pointerState; }

const Scene& CScene::getScene () const { return *this->getWallpaperData ().as<Scene> (); }

int CScene::getWidth () const { return this->m_camera->getWidth (); }

int CScene::getHeight () const { return this->m_camera->getHeight (); }

float CScene::getTime () const { return this->getContext ().getContext ().renderTime; }

float CScene::getDeltaTime () const {
    return this->getContext ().getContext ().renderTime - this->getContext ().getContext ().renderTimeLast;
}

float CScene::getFps () const {
    const float dt = this->getContext ().getContext ().renderTime - this->getContext ().getContext ().renderTimeLast;
    // Guard against the first frame (where g_TimeLast is 0 so dt == g_Time)
    // and division by zero on the very first call.
    if (dt <= 1e-6f) {
	return 60.0f;
    }
    return 1.0f / dt;
}

const glm::vec2* CScene::getMousePosition () const { return &this->m_mousePosition; }

const glm::vec2* CScene::getMousePositionLast () const { return &this->m_mousePositionLast; }

uint64_t CScene::getPointerJumps () const { return this->m_pointerJumps; }

const glm::vec2* CScene::getMousePositionNormalized () const { return &this->m_mousePositionNormalized; }

const glm::vec2* CScene::getParallaxPosition () const { return &this->m_parallaxPositionNormalized; }

namespace {
/** An object's own `visible` (the typed objects keep their own field) */
bool ownVisible (const Object& object) {
    if (object.is<Image> ()) {
	return object.as<Image> ()->visible->value->getBool ();
    }
    if (object.is<Particle> ()) {
	return object.as<Particle> ()->visible->value->getBool ();
    }
    return object.groupVisible == nullptr || object.groupVisible->value->getBool ();
}

/** An object's `parallaxDepth` (images and particles read their own, registered for scripts) */
glm::vec2 parallaxDepthOf (const Object& object) {
    if (object.is<Image> ()) {
	return object.as<Image> ()->parallaxDepth->value->getVec2 ();
    }
    if (object.is<Particle> ()) {
	return object.as<Particle> ()->parallaxDepth->value->getVec2 ();
    }
    return object.groupParallaxDepth == nullptr ? glm::vec2 (1.0f) : object.groupParallaxDepth->value->getVec2 ();
}
} // namespace

std::optional<int> CScene::composeOwnerOf (const Object& object) const {
    if (!this->m_composeOwnersBuilt) {
	this->m_composeOwnersBuilt = true;

	// only an ancestor listed before the object (so built before it: its setup already knows the target)
	std::map<int, std::pair<const Object*, size_t>> byId;
	size_t index = 0;
	for (const auto& cur : this->getScene ().objects) {
	    byId.emplace (cur->id, std::make_pair (cur.get (), index++));
	}
	index = 0;

	for (const auto& cur : this->getScene ().objects) {
	    std::optional<int> owner = std::nullopt;
	    const Object* at = cur.get ();

	    for (int depth = 0; at->parent.has_value () && depth < 32; depth++) {
		const auto parent = byId.find (at->parent.value ());
		if (parent == byId.end () || parent->second.first == cur.get ()) {
		    break;
		}
		at = parent->second.first;
		if (at->is<Image> () && at->as<Image> ()->model->passthrough) {
		    if (parent->second.second < index) {
			owner = at->id;
		    }
		    break;
		}
	    }

	    this->m_composeOwners.emplace (cur->id, owner);
	    index++;
	}
    }

    const auto it = this->m_composeOwners.find (object.id);
    return it == this->m_composeOwners.end () ? std::nullopt : it->second;
}

bool CScene::composesChildren (const Object& image) const {
    // builds the map
    static_cast<void> (this->composeOwnerOf (image));

    return std::ranges::any_of (this->m_composeOwners | std::views::values, [&image] (const auto& owner) {
	return owner.has_value () && owner.value () == image.id;
    });
}

bool CScene::isDependency (int id) const {
    if (!this->m_dependencyIds.has_value ()) {
	std::set<int> ids;
	for (const auto& object : this->getScene ().objects) {
	    ids.insert (object->dependencies.begin (), object->dependencies.end ());
	}
	this->m_dependencyIds = std::move (ids);
    }

    return this->m_dependencyIds->contains (id);
}

std::optional<int> CScene::drawingOwnerOf (const Object& object) const {
    const auto owner = this->composeOwnerOf (object);

    if (!owner.has_value ()) {
	return std::nullopt;
    }

    // a compose layer that couldn't be built leaves its subtree to the scene
    const CObject* image = this->getObject (owner.value ());
    if (image == nullptr || !image->is<Objects::CImage> () || !image->as<Objects::CImage> ()->drawsSubtree ()) {
	return std::nullopt;
    }

    return owner;
}

std::shared_ptr<const CFBO> CScene::getTargetFor (const Object& object) const {
    const auto owner = this->drawingOwnerOf (object);

    if (!owner.has_value ()) {
	return this->getFBO ();
    }

    return const_cast<CScene*> (this)->getComposeTarget (owner.value ());
}

bool CScene::targetKeepsAlpha (const Object& object) const {
    const auto owner = this->drawingOwnerOf (object);

    if (!owner.has_value ()) {
	return true;
    }

    return this->getObject (owner.value ())->as<Objects::CImage> ()->getImage ().copyBackground->value->getBool ();
}

std::shared_ptr<const CFBO> CScene::getComposeTarget (int id) {
    auto& target = this->m_composeTargets[id];

    if (target == nullptr) {
	const auto& scene = *this->getFBO ();
	target = std::make_shared<CFBO> (
	    "_rt_composeLayer_" + std::to_string (id), scene.getFormat (), TextureFlags_ClampUVs, 1.0f,
	    scene.getRealWidth (), scene.getRealHeight (), scene.getTextureWidth (0), scene.getTextureHeight (0)
	);
    }

    return target;
}

void CScene::renderComposed (int ownerId, const CFBO& target) {
    for (const auto& cur : this->m_objectsByRenderOrder) {
	const auto owner = this->drawingOwnerOf (cur->getObject ());
	if (!owner.has_value () || owner.value () != ownerId) {
	    continue;
	}

	// what draws to whatever is bound (text, particles' masks) draws into the layer
	glBindFramebuffer (GL_FRAMEBUFFER, target.getFramebuffer ());
	glViewport (0, 0, target.getRealWidth (), target.getRealHeight ());
	glColorMask (true, true, true, !this->targetKeepsAlpha (cur->getObject ()));

	cur->render ();
    }
}

bool CScene::isEffectivelyVisible (const Object& object) const {
    const Object* cur = &object;

    for (int depth = 0; depth <= 32; depth++) {
	if (!ownVisible (*cur)) {
	    return false;
	}
	if (!cur->parent.has_value ()) {
	    return true;
	}
	const CObject* parent = this->getObject (cur->parent.value ());
	if (parent == nullptr) {
	    return true;
	}
	cur = &parent->getObject ();
    }

    return true;
}

glm::vec2 CScene::getParallaxOffset (const Object& object) const {
    if (!this->getScene ().camera.parallax.enabled->value->getBool ()
	|| this->getContext ().getContext ().config.disableParallax) {
	return glm::vec2 (0.0f);
    }

    // the topmost ancestor's origin and depth move the whole subtree (GH 0x1401b9b50)
    const Object* root = &object;
    for (int depth = 0; root->parent.has_value () && depth < 32; depth++) {
	const CObject* parent = this->getObject (root->parent.value ());
	if (parent == nullptr) {
	    break;
	}
	root = &parent->getObject ();
    }

    const float amount = this->getScene ().camera.parallax.amount->value->getFloat ();
    const glm::vec2 origin = glm::vec2 (root->origin->value->getVec3 ());

    return (origin - this->m_parallaxPosition) * amount * parallaxDepthOf (*root);
}

void CScene::setParentOf (CObject& object, CObject* parent, const std::optional<std::string>& attachment) {
    // the scene's data is the layers' live state (as their DynamicValues are)
    auto& data = const_cast<Object&> (object.getObject ());
    data.parent = parent == nullptr ? std::nullopt : std::optional<int> (parent->getId ());
    data.attachment = parent == nullptr ? std::nullopt : attachment;
    // which compose layer draws what follows the parents
    this->m_composeOwners.clear ();
    this->m_composeOwnersBuilt = false;
}

glm::mat4 CScene::localMatrixOf (const Object& object) {
    glm::vec3 angles (0.0f);
    glm::vec3 scale (1.0f);

    if (object.is<Image> ()) {
	angles = object.as<Image> ()->angles->value->getVec3 ();
	scale = object.as<Image> ()->scale->value->getVec3 ();
    } else if (object.is<Particle> ()) {
	angles = object.as<Particle> ()->angles->value->getVec3 ();
	scale = object.as<Particle> ()->scale->value->getVec3 ();
    } else {
	angles = object.groupAngles->value->getVec3 ();
	scale = object.groupScale->value->getVec3 ();
    }

    // WE's object matrix (GH 0x1401b5170): the rotation rows from the angles (GH 0x14020af40: R = Rz · Ry · Rx in
    // column form) scaled per axis, then the origin
    glm::mat4 local = glm::translate (glm::mat4 (1.0f), object.origin->value->getVec3 ());
    local = glm::rotate (local, angles.z, glm::vec3 (0.0f, 0.0f, 1.0f));
    local = glm::rotate (local, angles.y, glm::vec3 (0.0f, 1.0f, 0.0f));
    local = glm::rotate (local, angles.x, glm::vec3 (1.0f, 0.0f, 0.0f));
    return glm::scale (local, scale);
}

const Object* CScene::getParentData (const Object& object) const {
    if (!object.parent.has_value ()) {
	return nullptr;
    }
    if (const CObject* parent = this->getObject (object.parent.value ()); parent != nullptr) {
	return &parent->getObject ();
    }
    // a parent that wasn't built (a layer whose shaders failed) still places its children: its scene data
    for (const auto& candidate : this->getScene ().objects) {
	if (candidate->id == object.parent.value ()) {
	    return candidate.get ();
	}
    }
    return nullptr;
}

glm::mat4 CScene::worldMatrixOf (const Object& object) const {
    // world = parent world · local (GH 0x1401b5170), bounded as resolveTransform is
    const Object* chain[33];
    int count = 0;
    const Object* cur = &object;
    chain[count++] = cur;

    while (cur->parent.has_value () && count < 33) {
	const Object* parent = this->getParentData (*cur);
	if (parent == nullptr || parent == &object) {
	    break;
	}
	cur = parent;
	chain[count++] = cur;
    }

    glm::mat4 world (1.0f);
    for (int i = count - 1; i >= 0; --i) {
	// a child pinned to its parent puppet's attachment: world = parent world · (bone · MDAT) · local
	// (GH 0x14024b530, the puppet's vtable +0x78)
	if (i + 1 < count && chain[i]->attachment.has_value ()) {
	    const CObject* parent = this->getObject (chain[i + 1]->id);
	    if (parent != nullptr && parent->is<Objects::CImage> ()) {
		glm::mat4 attachment (1.0f);
		if (const_cast<Objects::CImage*> (parent->as<Objects::CImage> ())
			->attachmentMatrix (*chain[i]->attachment, attachment)) {
		    world = world * attachment;
		}
	    }
	}
	world = world * this->placedLocalMatrixOf (*chain[i]);
    }

    return world;
}

glm::mat4 CScene::placedLocalMatrixOf (const Object& object) const {
    if (object.cameraZoom != nullptr) {
	if (const auto it = this->m_cameraPaths.find (object.id); it != this->m_cameraPaths.end () && it->second.local) {
	    return *it->second.local;
	}
    }
    return localMatrixOf (object);
}

bool CScene::drawsInWorld (const CObject& object) const {
    if (object.is<Objects::CModel> () || object.is<Objects::CParticle> ()) {
	return true;
    }

    return object.is<Objects::CImage> () && object.as<Objects::CImage> ()->isWorldPlaced ();
}

namespace {
/** WE's opaque blendings (GH 0x14024b830, GH 0x140225660: the material's blending 0 normal or 3 alphatocoverage) */
bool opaqueBlending (const Data::Model::Material* material) {
    if (material == nullptr || material->passes.empty () || material->passes.front () == nullptr) {
	return true;
    }
    const auto blending = material->passes.front ()->blending;
    return blending == BlendingMode_Unknown || blending == BlendingMode_Normal
	|| blending == BlendingMode_AlphaToCoverage;
}
} // namespace

bool CScene::drawsInOpaquePass (const CObject& object) const {
    // the object's flag 0x200, set by default (GH 0x14020b5d0: 0x4201) and cleared for translucent images, particles
    // and text (GH 0x1401be650, GH 0x140225660, GH 0x14027c1b0). A model keeps it whatever its materials: its draw
    // then takes only its opaque meshes (GH 0x140249320 reads the pass)
    if (object.is<Objects::CText> () || object.is<Objects::CParticle> ()) {
	return false;
    }
    if (object.is<Objects::CImage> ()) {
	const auto& image = object.as<Objects::CImage> ()->getImage ();
	return !image.model->passthrough && opaqueBlending (image.model->material.get ());
    }
    return true;
}

bool CScene::drawsInTranslucentPass (const CObject& object) const {
    // the object's flag 0x100: the scene puts it in its translucent list (GH 0x1401be650). A model has it when one of
    // its materials isn't opaque, or none was read (GH 0x14024b830)
    if (object.is<Objects::CText> () || object.is<Objects::CParticle> ()) {
	return true;
    }
    if (object.is<Objects::CImage> ()) {
	return !this->drawsInOpaquePass (object);
    }
    if (object.is<Objects::CModel> ()) {
	return object.as<Objects::CModel> ()->hasTranslucentMeshes ();
    }
    return false;
}

const std::vector<CScene::DrawEntry>& CScene::drawOrder () {
    this->m_sortedOrder.clear ();

    if (!this->m_camera->isPerspective () || !this->getScene ().transparentSorting) {
	for (auto* object : this->m_objectsByRenderOrder) {
	    this->m_sortedOrder.push_back ({ object, DrawPass::All });
	}
	return this->m_sortedOrder;
    }

    // transparentsorting in a 3D scene (GH 0x1401b9b50 when (flags & 0x1008) == 0x1000): first every object of the
    // render order whose flags have 0x200 and not 0x2 (the opaque ones), in that order, with the renderer's pass at 1;
    // then the translucent list (flag 0x100) sorted (GH 0x1401b6660, stable, comparator GH 0x1401cc550): `sortorder`
    // ascending, then dot (origin, the view direction) descending, farthest first; an object with flag 0x400 (a
    // full-screen or project layer) has the key −∞, so it draws last. The pass is 2 for those. LWE's own bloom image
    // isn't one of WE's objects: it stays last
    for (auto* object : this->m_objectsByRenderOrder) {
	if (object != this->m_bloomObject && this->drawsInOpaquePass (*object)) {
	    this->m_sortedOrder.push_back ({ object, DrawPass::Opaque });
	}
    }

    const glm::vec3 eye = this->m_camera->getWorldEye ();
    const glm::vec3 forward = this->m_camera->getWorldForward ();
    std::vector<std::pair<float, CObject*>> translucent;
    for (auto* object : this->m_objectsByRenderOrder) {
	if (object == this->m_bloomObject || !this->drawsInTranslucentPass (*object)) {
	    continue;
	}
	const bool flat = object->is<Objects::CImage> () && object->as<Objects::CImage> ()->getImage ().model->fullscreen;
	const float key = flat ? -std::numeric_limits<float>::infinity ()
			       : glm::dot (glm::vec3 (this->worldMatrixOf (object->getObject ())[3]) - eye, forward);
	translucent.emplace_back (key, object);
    }
    std::stable_sort (translucent.begin (), translucent.end (), [] (const auto& a, const auto& b) {
	const int sa = a.second->getObject ().sortOrder, sb = b.second->getObject ().sortOrder;
	return sa != sb ? sa < sb : a.first > b.first;
    });
    for (auto& [key, object] : translucent) {
	this->m_sortedOrder.push_back ({ object, DrawPass::Translucent });
    }

    if (this->m_bloomObject != nullptr) {
	this->m_sortedOrder.push_back ({ this->m_bloomObject, DrawPass::All });
    }

    return this->m_sortedOrder;
}

CScene::DrawPass CScene::currentDrawPass () const { return this->m_drawPass; }

namespace {
/** A light's tile at CScene::ShadowQuality (WE's "shadows" setting: disabled 0, low 1, medium 2 — the default, high 3,
 *  ultra 4, GH 0x14013f3f0): 256 px below high (GH 0x140282540: 512 high, 1024 ultra) */
constexpr float kShadowTile = 256.0f;
/** common_pbr_2.h's viewportPointCompensation for qualities 1 and 2 (0.48 high, 0.49 ultra): a cube face covers
 *  ±0.47 of its sub-tile, so WE renders it a little wider than 90° (94° at medium, FUN_140282580's DAT_1404d4488) */
constexpr float kPointCompensation = 0.47f;
constexpr int kAtlasColumns = 4;

/**
 * The clip matrix that draws into a tile what the lit material's header samples there: `view` then a right-handed
 * D3D perspective (depth 0 … 1) with x and y scaled by `sx` / `sy`, y negated (the header's v grows down the texture,
 * whose first row is the tile's first row: window y 0) and depth remapped to GL's −1 … 1 so the depth buffer holds
 * the D3D depth the header compares against
 */
glm::mat4 shadowClip (const glm::mat4& view, float sx, float sy, float nearZ, float farZ) {
    const float m22 = farZ / (nearZ - farZ);
    const float m32 = nearZ * farZ / (nearZ - farZ);
    glm::mat4 clip (0.0f);
    clip[0][0] = sx;
    clip[1][1] = -sy;
    clip[2][2] = 2.0f * m22 + 1.0f;
    clip[3][2] = 2.0f * m32;
    clip[2][3] = -1.0f;
    return clip * view;
}

/** The D3D projection (depth 0 … 1) the header's CalculateProjectedCoords applies to a spot's view */
glm::mat4 d3dPerspective (float sx, float sy, float nearZ, float farZ) {
    glm::mat4 projection (0.0f);
    projection[0][0] = sx;
    projection[1][1] = sy;
    projection[2][2] = farZ / (nearZ - farZ);
    projection[3][2] = nearZ * farZ / (nearZ - farZ);
    projection[2][3] = -1.0f;
    return projection;
}

/** common_pbr_2.h's CalculateProjectedCoordsPoint face views (+x, −x, +y, −y, +z, −z), for a light at `o` */
glm::mat4 pointFaceView (int face, const glm::vec3& o) {
    switch (face) {
	case 0: return glm::mat4 (0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, -o.z, -o.y, o.x, 1);
	case 1: return glm::mat4 (0, 0, 1, 0, 0, 1, 0, 0, -1, 0, 0, 0, o.z, -o.y, -o.x, 1);
	case 2: return glm::mat4 (1, 0, 0, 0, 0, 0, -1, 0, 0, 1, 0, 0, -o.x, -o.z, o.y, 1);
	case 3: return glm::mat4 (1, 0, 0, 0, 0, 0, 1, 0, 0, -1, 0, 0, -o.x, o.z, -o.y, 1);
	case 4: return glm::mat4 (-1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, 0, o.x, -o.y, o.z, 1);
	default: return glm::mat4 (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -o.x, -o.y, -o.z, 1);
    }
}
} // namespace

void CScene::updateLights () {
    // the lights the models' generated PerformLighting_V1 reads (GH 0x1401bf270 fills g_LCluster_* the same way; WE
    // culls them into clusters, LWE takes the first ones):
    //  origin (world position, radius), color (rgb · intensity, exponent), direction (a spot's world x axis,
    //  1 / (cos inner − cos outer)), extra.x (−cos outer / (cos inner − cos outer)); a point light: 0 and 1.
    //  extra.y: the flags (1 shadow, 2 cookie, 4 projected: a spot with either), extra.z: its projection (at most 16).
    //  Then the tubes: origin (the light's position, radius), direction (its far end: the world position of its
    //  `controlpoint`), extra.x 1. The directional lights: g_LDirectional_Color (rgb · intensity), _Direction (the
    //  light's −x axis: it shines along x like a spot; the zero minus the axis is inferred from the packer)
    auto& lights = this->m_lights;
    lights.count = 0;
    lights.tubes = 0;
    lights.projections = 0;
    lights.directional = 0;
    this->m_shadowViews.clear ();

    struct Projected {
	const Light* light;
	glm::mat4 world;
	int index;
	int slot;
    };
    std::vector<Projected> projected;
    std::vector<std::pair<const Light*, glm::mat4>> tubes;

    for (const auto& object : this->getScene ().objects) {
	if (!object->is<Light> ()) {
	    continue;
	}

	const auto& light = *object->as<Light> ();
	if (light.kind == LightData::Kind::Other || !this->isEffectivelyVisible (light)) {
	    continue;
	}

	const glm::mat4 world = this->worldMatrixOf (light);
	const float intensity = light.intensity->value->getFloat ();
	const glm::vec3 color = light.color->value->getVec3 () * intensity;

	if (light.kind == LightData::Kind::Directional) {
	    if (lights.directional < SceneLights::MaxDirectional && lights.directional < this->m_directionalCount) {
		const int d = lights.directional++;
		lights.directionalColor[d] = glm::vec4 (color, 0.0f);
		lights.directionalDirection[d] = glm::vec4 (-glm::vec3 (world[0]), 0.0f);
	    }
	    continue;
	}
	if (light.kind == LightData::Kind::Tube) {
	    tubes.emplace_back (&light, world);
	    continue;
	}
	if (lights.count >= SceneLights::Max) {
	    continue;
	}

	const int i = lights.count++;
	lights.origin[i] = glm::vec4 (glm::vec3 (world[3]), light.radius);
	lights.color[i] = glm::vec4 (color, light.exponent);

	const bool shadow = this->m_castsShadows && light.castShadow != nullptr && light.castShadow->value->getBool ();
	const bool cookie = light.kind == LightData::Kind::Spot && this->m_lightCookie != nullptr && light.useCookie != nullptr
	    && light.useCookie->value->getBool ();

	if (light.kind == LightData::Kind::Spot) {
	    const glm::vec3 axis = glm::vec3 (world[0]);
	    const glm::vec3 direction = glm::length (axis) > 0.0f ? glm::normalize (axis) : glm::vec3 (1.0f, 0.0f, 0.0f);
	    const float outer = std::cos (glm::radians (light.outerCone));
	    const float inner = std::cos (glm::radians (light.innerCone));
	    const float scale = 1.0f / std::max (inner - outer, 1e-4f);

	    lights.direction[i] = glm::vec4 (direction, scale);
	    lights.extra[i] = glm::vec4 (-outer * scale, 0.0f, 0.0f, 0.0f);
	} else {
	    lights.direction[i] = glm::vec4 (0.0f, 0.0f, -1.0f, 0.0f);
	    lights.extra[i] = glm::vec4 (1.0f, 0.0f, 0.0f, 0.0f);
	}

	if ((shadow || cookie) && lights.projections < SceneLights::MaxProjections) {
	    const int p = lights.projections++;
	    const int flags = light.kind == LightData::Kind::Spot ? 4 | (cookie ? 2 : 0) | (shadow ? 1 : 0) : 1;
	    lights.extra[i].y = static_cast<float> (flags);
	    lights.extra[i].z = static_cast<float> (p);
	    projected.push_back ({ &light, world, shadow ? p : -1, i });
	}
    }

    for (const auto& [light, world] : tubes) {
	if (lights.count + lights.tubes >= SceneLights::Max) {
	    break;
	}
	const int i = lights.count + lights.tubes++;
	const glm::vec3 a = glm::vec3 (world[3]);
	const glm::vec3 b = glm::vec3 (world * glm::vec4 (light->controlPoint, 1.0f));
	lights.origin[i] = glm::vec4 (a, light->radius);
	lights.color[i] = glm::vec4 (light->color->value->getVec3 () * light->intensity->value->getFloat (), light->exponent);
	lights.direction[i] = glm::vec4 (b, 0.0f);
	lights.extra[i] = glm::vec4 (1.0f, 0.0f, 0.0f, 0.0f);
    }

    if (projected.empty ()) {
	return;
    }

    // the atlas: a 256 px tile per projection, four to a row (WE packs them skyline-wise, GH 0x1401bf270; the place
    // doesn't show). It grows to fit and never shrinks, as WE's
    const int tiles = lights.projections;
    const float atlasW = static_cast<float> (std::min (tiles, kAtlasColumns)) * kShadowTile;
    const float atlasH = static_cast<float> ((tiles + kAtlasColumns - 1) / kAtlasColumns) * kShadowTile;
    if (this->m_shadowAtlas->getRealWidth () < atlasW || this->m_shadowAtlas->getRealHeight () < atlasH) {
	const uint32_t w = std::max (this->m_shadowAtlas->getRealWidth (), static_cast<uint32_t> (atlasW));
	const uint32_t h = std::max (this->m_shadowAtlas->getRealHeight (), static_cast<uint32_t> (atlasH));
	this->m_shadowAtlas->resize (w, h, w, h);
    }
    const float W = static_cast<float> (this->m_shadowAtlas->getRealWidth ());
    const float H = static_cast<float> (this->m_shadowAtlas->getRealHeight ());
    lights.atlasTexel = glm::vec4 (1.0f / W, 1.0f / H, W, H);

    int p = 0;
    for (const auto& item : projected) {
	const Light& light = *item.light;
	const float tx = static_cast<float> (p % kAtlasColumns) * kShadowTile;
	const float ty = static_cast<float> (p / kAtlasColumns) * kShadowTile;
	lights.projectionTransform[p] = glm::vec4 (tx / W, ty / H, kShadowTile / W, kShadowTile / H);
	const glm::vec3 origin = glm::vec3 (item.world[3]);
	// near: 0.05 (or the light's source size, for a point light), far: the radius (FUN_140282580)
	const float nearZ = light.kind == LightData::Kind::Point ? std::max (0.05f, light.lightSourceSize) : 0.05f;
	const float farZ = std::max (light.radius, nearZ + 0.01f);
	lights.pointProjection[p] = glm::vec4 (farZ / (nearZ - farZ), nearZ * farZ / (nearZ - farZ), -1.0f, 0.0f);

	if (light.kind == LightData::Kind::Spot) {
	    // its view looks along its x axis with its y axis up; the frustum is the outer cone (fov 2 · outercone)
	    const glm::vec3 x = glm::normalize (glm::vec3 (item.world[0]));
	    const glm::vec3 y = glm::length (glm::vec3 (item.world[1])) > 0.0f ? glm::normalize (glm::vec3 (item.world[1]))
									     : glm::vec3 (0.0f, 1.0f, 0.0f);
	    const glm::mat4 view = glm::lookAt (origin, origin + x, y);
	    const float scale = 1.0f / std::tan (glm::radians (std::clamp (light.outerCone, 0.5f, 89.5f)));
	    lights.projection[p] = d3dPerspective (scale, scale, nearZ, farZ) * view;
	    if (item.index >= 0) {
		this->m_shadowViews.push_back ({ glm::vec4 (tx, ty, kShadowTile, kShadowTile), shadowClip (view, scale, scale, nearZ, farZ) });
	    }
	} else {
	    // the six cube faces in a 2 x 3 grid of the tile (the header's viewportScale 0.5 x 0.3333 and its offsets)
	    const glm::vec2 face (kShadowTile * 0.5f, kShadowTile * 0.3333f);
	    // (2.8.485's header reads the faces' projection scale from direction.xy; w stays 0, so no spot falloff)
	    lights.direction[item.slot] = glm::vec4 (2.0f * kPointCompensation, 2.0f * kPointCompensation, 0.0f, 0.0f);
	    for (int f = 0; f < 6; f++) {
		const glm::vec4 rect (tx + (f % 2) * face.x, ty + (f / 2) * face.y, face.x, face.y);
		this->m_shadowViews.push_back (
		    { rect, shadowClip (pointFaceView (f, origin), 2.0f * kPointCompensation, 2.0f * kPointCompensation, nearZ, farZ) }
		);
	    }
	}
	p++;
    }
}

void CScene::renderShadows () {
    if (this->m_shadowViews.empty ()) {
	return;
    }

    // WE's pass (GH 0x1401c4f30): the atlas bound, its depth cleared, then every caster in up to six viewports at
    // once (its shaders pick g_ViewportViewProjectionMatrices[gl_InstanceID] and write gl_ViewportIndex). LWE draws a
    // viewport at a time (CModel::renderShadow), with a depth bias against acne (inferred: WE's rasterizer state for
    // the pass wasn't read)
    GLint previousFramebuffer = 0;
    glGetIntegerv (GL_FRAMEBUFFER_BINDING, &previousFramebuffer);
    glBindFramebuffer (GL_FRAMEBUFFER, this->m_shadowAtlas->getFramebuffer ());
    glViewport (0, 0, this->m_shadowAtlas->getRealWidth (), this->m_shadowAtlas->getRealHeight ());
    glDepthMask (GL_TRUE);
    glClearDepth (1.0);
    glClear (GL_DEPTH_BUFFER_BIT);
    glEnable (GL_POLYGON_OFFSET_FILL);
    // (the 9-tap filter at medium quality reaches about two texels: the slope term covers that)
    glPolygonOffset (4.0f, 16.0f);

    for (const auto& cur : this->m_objectsByRenderOrder) {
	if (cur->is<Objects::CModel> ()) {
	    cur->as<Objects::CModel> ()->renderShadow (this->m_shadowAtlas, this->m_shadowViews);
	}
    }

    glDisable (GL_POLYGON_OFFSET_FILL);
    glDisable (GL_DEPTH_TEST);
    glDepthMask (GL_FALSE);
    glBindFramebuffer (GL_FRAMEBUFFER, previousFramebuffer);
}

const std::vector<CScene::ShadowView>& CScene::getShadowViews () const { return this->m_shadowViews; }

bool CScene::castsShadows () const { return this->m_castsShadows; }

std::shared_ptr<const TextureProvider> CScene::getLightCookie () const { return this->m_lightCookie; }

int CScene::directionalLightCount () const { return this->m_directionalCount; }

std::shared_ptr<const CFBO> CScene::getShadowAtlas () const { return this->m_shadowAtlas; }

const CScene::SceneLights& CScene::getLights () const { return this->m_lights; }

bool CScene::samplePath (float dt, SceneData::Camera::PathKey& out) {
    const auto& paths = this->getScene ().camera.paths;
    if (paths.empty ()) {
	return false;
    }
    if (this->m_pathIndex >= paths.size ()) {
	this->m_pathIndex = 0;
	this->m_pathKey = 0;
	this->m_pathTime = 0.0f;
    }
    const auto& path = paths[this->m_pathIndex];
    if (path.keys.empty ()) {
	this->m_pathIndex = (this->m_pathIndex + 1) % paths.size ();
	return false;
    }
    const auto& keys = path.keys;
    const size_t k = std::min (this->m_pathKey, keys.size () - 1);
    const auto& a = keys[k];
    float boundary;

    // GH 0x1401b8af0, literally: before its key's time a key holds (until the next key's time plus its own), the last
    // key holds until the duration less its time; between two keys a cubic Hermite whose tangents are both half the
    // difference: p = h00 a + h10 m + h01 b + h11 m, m = (b − a) / 2
    if (this->m_pathTime < a.time) {
	boundary = (k + 1 < keys.size () ? keys[k + 1].time : 0.0f) + a.time;
	out = a;
    } else if (k + 1 >= keys.size ()) {
	boundary = path.duration - a.time;
	out = a;
    } else {
	const auto& b = keys[k + 1];
	boundary = b.time;
	const float span = b.time - a.time;
	const float s = span > 0.0f ? (this->m_pathTime - a.time) / span : 1.0f;
	const float s2 = s * s, s3 = s2 * s;
	const float h00 = 2.0f * s3 - 3.0f * s2 + 1.0f, h10 = s3 - 2.0f * s2 + s, h01 = 3.0f * s2 - 2.0f * s3,
		    h11 = s3 - s2;
	auto hermite = [&] (auto p0, auto p1) {
	    const auto m = (p1 - p0) * 0.5f;
	    return p0 * h00 + m * h10 + p1 * h01 + m * h11;
	};
	out.time = this->m_pathTime;
	out.eye = hermite (a.eye, b.eye);
	out.center = hermite (a.center, b.center);
	out.up = hermite (a.up, b.up);
	out.zoom = hermite (a.zoom, b.zoom);
    }

    this->m_pathTime += dt;
    if (boundary < this->m_pathTime) {
	const size_t next = k + 1;
	if (next >= keys.size () || path.duration <= keys[next].time) {
	    this->m_pathIndex = (this->m_pathIndex + 1) % paths.size ();
	    this->m_pathKey = 0;
	    this->m_pathTime = 0.0f;
	} else {
	    this->m_pathKey = next;
	}
    }
    return true;
}

float CScene::fadeAlpha () const {
    // WE 2.8.797's fade draw (GH 0x14016bd90) tests only the flag and a non-empty camera.paths, and reads the path
    // clock wherever the path update (GH 0x140175620) left it: an active camera object holds that clock, at 0 from the
    // start, so the fade stays at 1 and fade.json's colour covers the scene (WE's capture of 1174926427 with a path
    // and a camera object). Over the last 0.5 s of a path the scene fades out, over its first 0.5 s in
    const auto& camera = this->getScene ().camera;
    if (camera.fade == nullptr || !camera.fade->value->getBool () || camera.paths.empty ()
	|| this->m_pathIndex >= camera.paths.size ()) {
	return 0.0f;
    }
    const float duration = camera.paths[this->m_pathIndex].duration;
    float remaining = duration - this->m_pathTime;
    if (remaining >= 0.5f) {
	if (remaining <= duration - 0.5f) {
	    return 0.0f;
	}
	remaining = duration - remaining;
    }
    return glm::clamp (1.0f - 2.0f * remaining, 0.0f, 1.0f);
}

void CScene::renderFade () {
    const float alpha = this->fadeAlpha ();
    if (alpha <= 0.0f) {
	return;
    }
    if (this->m_fadeProgram == 0) {
	const char* vs = "#version 330\nconst vec2 p[3] = vec2[3] (vec2 (-1.0, -1.0), vec2 (3.0, -1.0), vec2 (-1.0, 3.0));\n"
			 "void main () { gl_Position = vec4 (p[gl_VertexID], 0.0, 1.0); }\n";
	const char* fs = "#version 330\nuniform vec4 u_Color;\nout vec4 o_Color;\nvoid main () { o_Color = u_Color; }\n";
	const GLuint v = glCreateShader (GL_VERTEX_SHADER), f = glCreateShader (GL_FRAGMENT_SHADER);
	glShaderSource (v, 1, &vs, nullptr);
	glCompileShader (v);
	glShaderSource (f, 1, &fs, nullptr);
	glCompileShader (f);
	this->m_fadeProgram = glCreateProgram ();
	glAttachShader (this->m_fadeProgram, v);
	glAttachShader (this->m_fadeProgram, f);
	glLinkProgram (this->m_fadeProgram);
	glDeleteShader (v);
	glDeleteShader (f);
    }
    // fade.frag: vec4 (color · 0.7, g_Alpha), `color` the material's tint ← the project's `schemecolor`
    // (usershadervalues; the shader's default 0.315 0.135 0.1125). Inferred: the binding of a project property
    // named schemecolor
    glm::vec3 tint (0.315f, 0.135f, 0.1125f);
    const auto& properties = this->getScene ().project.properties;
    if (const auto it = properties.find ("schemecolor"); it != properties.end () && it->second != nullptr) {
	tint = it->second->getVec3 ();
    }
    glBindFramebuffer (GL_FRAMEBUFFER, this->getWallpaperFramebuffer ());
    glViewport (0, 0, this->m_sceneFBO->getRealWidth (), this->m_sceneFBO->getRealHeight ());
    glDisable (GL_DEPTH_TEST);
    glDisable (GL_CULL_FACE);
    glEnable (GL_BLEND);
    glBlendFunc (GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glColorMask (true, true, true, false);
    glUseProgram (this->m_fadeProgram);
    glUniform4f (glGetUniformLocation (this->m_fadeProgram, "u_Color"), tint.r * 0.7f, tint.g * 0.7f, tint.b * 0.7f,
		 alpha);
    glDrawArrays (GL_TRIANGLES, 0, 3);
    glColorMask (true, true, true, true);
}

void CScene::fillWithBackground (
    const CFBO& picture, GLuint copyPosition, const glm::mat4& copyProjection, GLuint scenePosition,
    const glm::mat4& screenProjection, const CFBO& background
) {
    if (this->m_backgroundProgram == 0) {
	const char* vs = "#version 330\nlayout (location = 0) in vec3 a_Copy;\nlayout (location = 1) in vec3 a_Scene;\n"
			 "uniform mat4 u_Copy;\nuniform mat4 u_Screen;\nout vec4 v_Screen;\n"
			 "void main () { gl_Position = u_Copy * vec4 (a_Copy, 1.0); v_Screen = u_Screen * vec4 (a_Scene, 1.0); }\n";
	// the divide per pixel: a perspective layer's corners carry their own w
	const char* fs = "#version 330\nuniform sampler2D u_Background;\nin vec4 v_Screen;\nout vec4 o_Color;\n"
			 "void main () { o_Color = vec4 (texture (u_Background, v_Screen.xy / v_Screen.w * 0.5 + 0.5).rgb, 0.0); }\n";
	const GLuint v = glCreateShader (GL_VERTEX_SHADER), f = glCreateShader (GL_FRAGMENT_SHADER);
	glShaderSource (v, 1, &vs, nullptr);
	glCompileShader (v);
	glShaderSource (f, 1, &fs, nullptr);
	glCompileShader (f);
	this->m_backgroundProgram = glCreateProgram ();
	glAttachShader (this->m_backgroundProgram, v);
	glAttachShader (this->m_backgroundProgram, f);
	glLinkProgram (this->m_backgroundProgram);
	glDeleteShader (v);
	glDeleteShader (f);
	glGenVertexArrays (1, &this->m_backgroundVao);
    }
    glBindFramebuffer (GL_FRAMEBUFFER, picture.getFramebuffer ());
    glViewport (0, 0, static_cast<GLsizei> (picture.getRealWidth ()), static_cast<GLsizei> (picture.getRealHeight ()));
    glDisable (GL_BLEND);
    glDisable (GL_DEPTH_TEST);
    glDisable (GL_CULL_FACE);
    glColorMask (true, true, true, true);
    // the quad may cover less than the picture (padding): the rest is transparent black
    GLfloat previousClearColor[4] = {};
    glGetFloatv (GL_COLOR_CLEAR_VALUE, previousClearColor);
    glClearColor (0.0f, 0.0f, 0.0f, 0.0f);
    glClear (GL_COLOR_BUFFER_BIT);
    glClearColor (previousClearColor[0], previousClearColor[1], previousClearColor[2], previousClearColor[3]);
    glUseProgram (this->m_backgroundProgram);
    glUniformMatrix4fv (glGetUniformLocation (this->m_backgroundProgram, "u_Copy"), 1, GL_FALSE, glm::value_ptr (copyProjection));
    glUniformMatrix4fv (
	glGetUniformLocation (this->m_backgroundProgram, "u_Screen"), 1, GL_FALSE, glm::value_ptr (screenProjection)
    );
    glActiveTexture (GL_TEXTURE0);
    glBindTexture (GL_TEXTURE_2D, background.getTextureID (0));
    glUniform1i (glGetUniformLocation (this->m_backgroundProgram, "u_Background"), 0);
    glBindVertexArray (this->m_backgroundVao);
    glEnableVertexAttribArray (0);
    glBindBuffer (GL_ARRAY_BUFFER, copyPosition);
    glVertexAttribPointer (0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
    glEnableVertexAttribArray (1);
    glBindBuffer (GL_ARRAY_BUFFER, scenePosition);
    glVertexAttribPointer (1, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
    glDrawArrays (GL_TRIANGLES, 0, 6);
    glDisableVertexAttribArray (0);
    glDisableVertexAttribArray (1);
}

void CScene::updateCameraPaths (float dt) {
    for (const auto& objectPtr : this->getScene ().objects) {
	const Object& object = *objectPtr;

	if (object.cameraZoom == nullptr || object.cameraPaths.empty ()) {
	    continue;
	}

	CameraPathState& state = this->m_cameraPaths [object.id];

	if (!state.started) {
	    // the load keeps the paths visible then, in order (GH 0x14023d390: the set +0x2f8 and the queue +0x338)
	    state.started = true;
	    for (size_t i = 0; i < object.cameraPaths.size (); i++) {
		if (object.cameraPaths [i].visible->value->getBool ()) {
		    state.usable.push_back (static_cast<int> (i));
		    state.queue.push_back (static_cast<int> (i));
		}
	    }
	}
	// a hidden camera (or one under a hidden parent) holds its path where it is; one without visible paths does
	// nothing
	if (state.usable.empty () || !this->isEffectivelyVisible (object)) {
	    continue;
	}
	if (state.current >= 0) {
	    const auto& timeline = *object.cameraPaths [state.current].timeline;

	    if ((timeline.getFlags () & PropertyAnimation::Finished) == 0) {
		this->playCameraPath (object, state, dt);
		continue;
	    }
	    // a finished path (a `single` one at its end) goes back to its start for next time, and the next one plays
	    // from this frame on
	    object.cameraPaths [state.current].timeline->play ();
	}
	if (this->pickCameraPath (object, state)) {
	    this->playCameraPath (object, state, dt);
	} else {
	    state.current = -1;
	}
    }
}

bool CScene::pickCameraPath (const Object& camera, CameraPathState& state) {
    const auto playable = [&camera] (int index) { return camera.cameraPaths [index].visible->value->getBool (); };
    const int count = static_cast<int> (camera.cameraPaths.size ());

    if (camera.cameraQueueSequential) {
	// the next in order, all of them (hidden ones too) tried once
	for (int tries = count; tries > 0; tries--) {
	    state.current = (state.current + 1) % count;
	    if (playable (state.current)) {
		return true;
	    }
	}
	return false;
    }
    // random: a queue of the paths visible at load, drawn from at random and filled again once empty. The draw is
    // uniform over the queue (std::uniform_int_distribution, GH 0x14007fb80), then the first entry from there on
    // (wrapping) that isn't the path just played; with only that one left it plays again. Up to twice as many draws as
    // there are paths
    state.current = -1;
    for (int tries = count * 2; tries > 0; tries--) {
	if (state.queue.empty ()) {
	    state.queue = state.usable;
	}
	const int size = static_cast<int> (state.queue.size ());
	const int drawn = std::uniform_int_distribution<int> (0, size - 1) (this->m_cameraPathRng);
	int at = drawn;
	for (int i = 0; i < size; i++) {
	    const int candidate = (drawn + i) % size;
	    if (!state.last.has_value () || state.queue [candidate] != *state.last) {
		at = candidate;
		break;
	    }
	}
	const int index = state.queue [at];
	state.queue.erase (state.queue.begin () + at);
	state.current = index;
	state.last = index;
	if (playable (index)) {
	    return true;
	}
    }
    return false;
}

void CScene::playCameraPath (const Object& camera, CameraPathState& state, float dt) {
    auto& timeline = *camera.cameraPaths [state.current].timeline;

    timeline.advance (dt);

    // the frame pair and blend (GH 0x14023d790): f = time / spf held in [0, length]; n = f's whole part held in
    // [0, length − 1]; the blend f − n reaches 1 at the end, so a finished path rests on its last frame
    const int length = timeline.getLength ();
    const float frame = std::clamp (timeline.getTime () / (1.0f / timeline.getFps ()), 0.0f, static_cast<float> (length));
    const int from = std::clamp (static_cast<int> (frame), 0, length - 1);
    const int to = from + 1;
    const float blend = frame - static_cast<float> (from);
    const auto& curves = timeline.getCurves ();
    const auto sample = [&curves, from, to, blend] (size_t curve, float current) {
	if (curves [curve].empty ()) {
	    return current;
	}
	return PropertyAnimation::evaluate (curves [curve], from) * (1.0f - blend)
	    + PropertyAnimation::evaluate (curves [curve], to) * blend;
    };

    // a curve without keys keeps the camera's own value, from its world matrix (GH 0x14023e010): the eye at its
    // translation, the centre one unit down its −z axis, up its y axis
    const glm::mat4 world = this->worldMatrixOf (camera);
    glm::vec3 eye (world [3]);
    glm::vec3 center = eye - glm::normalize (glm::vec3 (world [2]));
    glm::vec3 up = glm::normalize (glm::vec3 (world [1]));

    for (size_t i = 0; i < 3; i++) {
	eye [i] = sample (ObjectData::EyeX + i, eye [i]);
	center [i] = sample (ObjectData::CenterX + i, center [i]);
	up [i] = sample (ObjectData::UpX + i, up [i]);
    }

    // WE turns the look-at into the camera's origin (the eye) and angles; the same matrix here, the camera's
    // own scale kept: its −z axis looks at the centre, its y axis is up made square to it
    const glm::mat4 look = glm::inverse (glm::lookAt (eye, center, up));
    bool finite = true;
    for (int c = 0; c < 4; c++) {
	for (int r = 0; r < 4; r++) {
	    finite = finite && std::isfinite (look [c][r]);
	}
    }
    if (finite) {
	state.local = glm::scale (look, camera.groupScale->value->getVec3 ());
    }

    // a 2D scene's path sets the zoom (1 without a zoom curve), a 3D one's the fov (50 without a fov curve); the
    // camera update takes them instead of the camera's own
    if (!this->m_camera->isPerspective ()) {
	state.zoom = sample (ObjectData::Zoom, 1.0f);
    } else {
	state.fov = sample (ObjectData::Fov, 50.0f);
    }
}

const CScene::CameraPathState* CScene::playingCameraPath (const Object& camera) const {
    const auto it = this->m_cameraPaths.find (camera.id);
    return it == this->m_cameraPaths.end () || it->second.current < 0 ? nullptr : &it->second;
}

void CScene::updateCamera () {
    const auto& camera = this->getScene ().camera;

    // the camera objects' own paths first: they move their cameras before the view is worked out (each camera's
    // update runs before the scene's camera update, GH 0x140175620)
    this->updateCameraPaths (std::max (
	0.0f, this->getContext ().getContext ().renderTime - this->getContext ().getContext ().renderTimeLast
    ));

    if (this->m_camera->isPerspective ()) {
	// a 3D scene's view (GH 0x1401b8af0): the active camera object's — the last visible one — places the eye at
	// its world position, looking down its −z axis with its y axis up, at its fov; else the scene's camera at
	// general.fov; a camera playing its own path is where the path put it, at the path's fov. Then the shake moves
	// the eye and the centre alike (GH 0x1401c7680 with z = sin t, the amplitude in world units · 0.1). The
	// parallax and the zoom of a 3D camera are not done
	glm::vec3 eye = this->m_camera->getEye ();
	glm::vec3 center = this->m_camera->getCenter ();
	glm::vec3 up = this->m_camera->getUp ();
	float fov = this->m_camera->getFov ();
	bool cameraObject = false;

	for (auto it = this->getScene ().objects.rbegin (); it != this->getScene ().objects.rend (); ++it) {
	    const Object& object = **it;

	    if (object.cameraZoom == nullptr || !this->isEffectivelyVisible (object)) {
		continue;
	    }
	    cameraObject = true;

	    const glm::mat4 world = this->worldMatrixOf (object);
	    eye = glm::vec3 (world[3]);
	    center = eye - glm::vec3 (world[2]);
	    up = glm::vec3 (world[1]);
	    if (const auto* path = this->playingCameraPath (object); path != nullptr) {
		fov = path->fov;
	    } else if (object.cameraFov != nullptr) {
		fov = object.cameraFov->value->getFloat ();
	    }
	    break;
	}

	// no active camera object: the camera paths play (an active one takes precedence, GH 0x1401b8af0)
	if (SceneData::Camera::PathKey key {}; !cameraObject
	    && this->samplePath (std::max (0.0f, this->getContext ().getContext ().renderTime
						     - this->getContext ().getContext ().renderTimeLast),
				 key)) {
	    eye = key.eye;
	    center = key.center;
	    up = key.up;
	}

	glm::vec3 offset (0.0f);

	if (camera.shake.enabled->value->getBool ()) {
	    const float speed = camera.shake.speed->value->getFloat ();
	    const float t = speed * speed * this->getContext ().getContext ().renderTime;
	    glm::vec3 shake (std::cos (t), std::sin (t * 1.333f), std::sin (t));
	    const float roughness = std::pow (camera.shake.roughness->value->getFloat (), 3.0f);

	    if (roughness > 0.001f && roughness != 1.0f) {
		const float length = glm::length (shake);

		if (length > 0.0f) {
		    shake *= std::pow (length, roughness) / length;
		}
	    }

	    offset = shake * (camera.shake.amplitude->value->getFloat () * 0.1f);
	}

	this->m_camera->setPerspectiveFov (fov);
	this->m_camera->setPerspectiveView (eye + offset, center + offset, up);
	return;
    }

    const float width = this->m_camera->getWidth ();
    const float height = this->m_camera->getHeight ();
    const float dt = std::max (
	0.0f, this->getContext ().getContext ().renderTime - this->getContext ().getContext ().renderTimeLast
    );

    // the camera position, in scene units (y up), relative to the default 2D camera. Its shake (FUN_1401c7680):
    // a point on cos(t), sin(1.333 t) with t = speed² · g_Time, its length raised to `roughness` (unless that is
    // ≤ 0.001 or 1), times amplitude · 0.01 · the scene height (2D: no z)
    glm::vec2 cameraPosition (0.0f);

    if (camera.shake.enabled->value->getBool ()) {
	const float speed = camera.shake.speed->value->getFloat ();
	const float t = speed * speed * this->getContext ().getContext ().renderTime;
	glm::vec2 shake (std::cos (t), std::sin (t * 1.333f));
	const float roughness = std::pow (camera.shake.roughness->value->getFloat (), 3.0f);

	if (roughness > 0.001f && roughness != 1.0f) {
	    const float length = glm::length (shake);

	    if (length > 0.0f) {
		shake *= std::pow (length, roughness) / length;
	    }
	}

	cameraPosition += shake * (height * 0.1f * camera.shake.amplitude->value->getFloat () * 0.1f);
    }

    // the zoom: general.zoom times the active camera object's (the last visible one whose parents are visible)
    float zoom = camera.zoom == nullptr ? 1.0f : camera.zoom->value->getFloat ();
    bool cameraObject = false;

    for (auto it = this->getScene ().objects.rbegin (); it != this->getScene ().objects.rend (); ++it) {
	const Object& object = **it;

	if (object.cameraZoom == nullptr) {
	    continue;
	}

	if (this->isEffectivelyVisible (object)) {
	    // a playing path's zoom stands in for the camera's own (GH 0x140175620 reads the path's +0x3b8)
	    const auto* path = this->playingCameraPath (object);
	    zoom *= path != nullptr ? path->zoom : object.cameraZoom->value->getFloat ();
	    cameraObject = true;
	    // its world position is the eye (GH 0x140175620 in 2.8.797: the camera's world translation → the scene's
	    // eye, as in 3D). The 2D default eye is 0 0 0, so origin 0 0 frames the canvas and the origin pans the view
	    // in scene units, y up: a script or user property moving it moves the view live
	    cameraPosition += glm::vec2 (this->worldMatrixOf (object)[3]);
	    break;
	}
    }

    // no active camera object: the camera paths play. A key's zoom replaces general.zoom (+0x114 takes it instead
    // of +0x13c) and its eye moves the camera from the scene's (y up, scene units)
    if (SceneData::Camera::PathKey key {}; !cameraObject && this->samplePath (dt, key)) {
	zoom = key.zoom;
	cameraPosition += glm::vec2 (key.eye - this->m_camera->getEye ());
    }

    // the mouse parallax: a target from the cursor (y up), centred at mouseinfluence 0, eased in by
    // k = min (1, (1 − delay / 3) · 10 · dt), or snapped to with a delay ≤ 0
    if (camera.parallax.enabled->value->getBool () && !this->getContext ().getContext ().config.disableParallax) {
	const float influence = camera.parallax.mouseInfluence->value->getFloat ();
	const float delay = camera.parallax.delay->value->getFloat ();
	const float mx = glm::clamp (this->m_mousePosition.x, 0.0f, 1.0f);
	const float my = glm::clamp (this->m_mousePosition.y, 0.0f, 1.0f);
	const glm::vec2 target = glm::vec2 (
				     width * (0.5f * (1.0f - influence) + mx * influence),
				     height * (0.5f * (1.0f - influence) + (1.0f - my) * influence)
				 )
	    + cameraPosition;

	if (delay <= 0.0f) {
	    this->m_parallaxPosition = target;
	} else {
	    const float k = std::min (1.0f, (1.0f - delay / 3.0f) * 10.0f * dt);
	    this->m_parallaxPosition += (target - this->m_parallaxPosition) * k;
	}

	if (width > 0.0f && height > 0.0f) {
	    this->m_parallaxPositionNormalized = glm::clamp (
		this->m_parallaxPosition / glm::vec2 (width, height), glm::vec2 (0.0f), glm::vec2 (1.0f)
	    );
	}
    }

    // the view: zoom about the scene's centre, then the camera position. The camera moves before the zoom, so the
    // picture moves by the camera position times the zoom (WE's captures of 3042492564 and 3516174947 with a moved
    // camera object). LWE's world has the centre at 0 and y down
    glm::mat4 adjust = glm::scale (glm::mat4 (1.0f), glm::vec3 (zoom, zoom, 1.0f));
    adjust = glm::translate (adjust, glm::vec3 (-cameraPosition.x, cameraPosition.y, 0.0f));
    this->m_camera->setViewAdjust (adjust);
}

std::mt19937& CScene::getParticleRng () { return this->m_particleRng; }

const std::vector<CObject*>& CScene::getObjectsByRenderOrder () const { return this->m_objectsByRenderOrder; }

bool CScene::scriptsReachEffects () const { return this->getScene ().scriptsReachEffects; }

const std::vector<CObject*>& CScene::getLayers () const { return this->m_layers; }

CObject* CScene::createLayer (const std::string& config) {
    using WallpaperEngine::Data::Parsers::ObjectParser;
    WallpaperEngine::Data::JSON::JSON json;

    try {
	json = WallpaperEngine::Data::JSON::JSON::parse (config);
    } catch (const std::exception& e) {
	sLog.error ("createLayer: the configuration is not JSON: ", e.what ());
	return nullptr;
    }

    if (!json.is_object ()) {
	return nullptr;
    }

    if (this->m_nextCreatedId == 0) {
	int top = 0;
	for (const auto& object : this->getScene ().objects) {
	    top = std::max (top, object->id);
	}
	this->m_nextCreatedId = top + 1;
    }

    const int id = this->m_nextCreatedId++;
    json["id"] = id;
    if (!json.contains ("name") || !json["name"].is_string ()) {
	// the asset it was made from, as the editor names a new layer
	std::string name = "layer";
	for (const char* key : { "image", "particle", "sound", "model" }) {
	    if (json.contains (key) && json[key].is_string ()) {
		name = json[key].get<std::string> ();
		break;
	    }
	}
	if (json.contains ("text")) {
	    name = "text";
	}
	json["name"] = name;
    }
    json.erase ("parent");
    json.erase ("dependencies");

    try {
	this->m_createdObjects.push_back (ObjectParser::parse (json, this->getScene ().project));
    } catch (const std::exception& e) {
	sLog.error ("createLayer: ", e.what ());
	WPENGINE_HEALTH ("dropped", { { "object", id }, { "object_name", json["name"] }, { "reason", WallpaperEngine::Health::brief (std::string ("createLayer: ") + e.what ()) } });
	return nullptr;
    }

    CObject* object = this->dispatchObjectType (*this->m_createdObjects.back ());

    if (object == nullptr) {
	return nullptr;
    }

    this->m_objects.emplace (object->getId (), object);
    this->m_layers.push_back (object);
    // drawn last, before the bloom
    auto at = this->m_bloomObject == nullptr ? this->m_objectsByRenderOrder.end ()
					      : std::ranges::find (this->m_objectsByRenderOrder, this->m_bloomObject);
    this->m_objectsByRenderOrder.insert (at, object);
    this->m_composeOwners.clear ();
    this->m_composeOwnersBuilt = false;
    return object;
}

int CScene::createScriptModel (Objects::Puppet::Model model) {
    const int id = this->m_nextScriptModel++;
    this->m_scriptModels[id] = ScriptModel { .model = std::move (model) };
    return id;
}

CScene::ScriptModel* CScene::scriptModel (int id) {
    const auto it = this->m_scriptModels.find (id);
    return it == this->m_scriptModels.end () ? nullptr : &it->second;
}

bool CScene::destroyScriptModel (int id) {
    // "if a layer still exists that is using this model, it will be deleted once that layer is removed": a layer keeps
    // the copy it built from; the data goes now
    return this->m_scriptModels.erase (id) > 0;
}

bool CScene::destroyLayer (CObject* layer) {
    const auto it = std::ranges::find (this->m_layers, layer);

    if (layer == nullptr || it == this->m_layers.end ()) {
	return false;
    }

    this->m_layers.erase (it);
    if (const auto drawn = std::ranges::find (this->m_objectsByRenderOrder, layer);
	drawn != this->m_objectsByRenderOrder.end ()) {
	this->m_objectsByRenderOrder.erase (drawn);
    }
    if (auto* sound = layer->asOrNull<Objects::CSound> ()) {
	sound->stop ();
    }
    if (const auto* scriptable = layer->asOrNull<Scripting::ScriptableObject> ()) {
	this->m_scriptEngine->dispatchEvent ("destroy", JS_UNDEFINED, scriptable);
    }
    this->m_destroyed.push_back (layer);
    return true;
}

bool CScene::isLayerAlive (const CObject* layer) const {
    return std::ranges::find (this->m_destroyed, layer) == this->m_destroyed.end ();
}

bool CScene::sortLayer (CObject* layer, int index) {
    const auto from = std::ranges::find (this->m_layers, layer);

    if (from == this->m_layers.end () || this->m_layers.empty ()) {
	return false;
    }

    index = std::clamp (index, 0, static_cast<int> (this->m_layers.size ()) - 1);
    this->m_layers.erase (from);
    this->m_layers.insert (this->m_layers.begin () + index, layer);

    // the draw order follows: the layer goes right before the layer that now comes after it (or after the one
    // before it, when it is last)
    const auto drawn = std::ranges::find (this->m_objectsByRenderOrder, layer);

    if (drawn == this->m_objectsByRenderOrder.end ()) {
	return true;
    }

    this->m_objectsByRenderOrder.erase (drawn);

    auto at = this->m_objectsByRenderOrder.end ();

    if (static_cast<size_t> (index) + 1 < this->m_layers.size ()) {
	at = std::ranges::find (this->m_objectsByRenderOrder, this->m_layers[index + 1]);
    } else if (index > 0) {
	at = std::ranges::find (this->m_objectsByRenderOrder, this->m_layers[index - 1]);
	if (at != this->m_objectsByRenderOrder.end ()) {
	    ++at;
	}
    }

    // the bloom object stays last
    if (at == this->m_objectsByRenderOrder.end () && this->m_bloomObject != nullptr) {
	at = std::ranges::find (this->m_objectsByRenderOrder, this->m_bloomObject);
    }

    this->m_objectsByRenderOrder.insert (at, layer);
    return true;
}

const CObject* CScene::getObject (int id) const {
    const auto object = this->m_objects.find (id);
    return object == this->m_objects.end () ? nullptr : object->second;
}
