#include "ObjectParser.h"
#include "EffectParser.h"
#include "MaterialParser.h"
#include "ModelParser.h"

#include "../Model/Object.h"
#include "../Model/Project.h"
#include "DynamicValueParser.h"
#include "ShaderConstantParser.h"
#include "TextureParser.h"
#include "UserSettingParser.h"
#include "WallpaperEngine/Data/Builders/ColorBuilder.h"
#include "WallpaperEngine/Health.h"
#include "WallpaperEngine/Logging/Log.h"

#include <algorithm>
#include <glm/gtc/constants.hpp>
#include <sstream>

using namespace WallpaperEngine::Data::Parsers;
using namespace WallpaperEngine::Data::Model;

namespace {
/**
 * A camera object's `path` file and `queuemode` (2.8.797: the camera's load GH 0x14023d390 reads `paths`, each entry
 * through GH 0x14023e5d0 — `options` through the keyframe timeline's parser GH 0x140288580, `center` / `eye` / `up` as
 * three curves each (GH 0x14023cef0), `zoom` and `fov` as one each, when they are lists). A path whose options make no
 * timeline (fps or length not above 0) is dropped
 */
void parseCameraPaths (const JSON& it, const Project& project, ObjectData& data) {
    if (const auto mode = it.find ("queuemode"); mode != it.end () && mode->is_string ()) {
	data.cameraQueueSequential = mode->get<std::string> () == "sequential";
    }
    const auto file = it.find ("path");
    if (file == it.end () || !file->is_string () || file->get<std::string> ().empty ()) {
	return;
    }
    try {
	const auto paths = JSON::parse (project.assetLocator->readString (file->get<std::string> ()));
	const auto list = paths.find ("paths");
	if (list == paths.end () || !list->is_array ()) {
	    return;
	}
	for (const auto& path : *list) {
	    if (!path.is_object ()) {
		continue;
	    }
	    const auto options = path.find ("options");
	    if (options == path.end () || !options->is_object ()) {
		continue;
	    }
	    const auto number = [&options] (const char* key) {
		const auto value = options->find (key);
		return value != options->end () && value->is_number () ? value->get<float> () : 0.0f;
	    };
	    const auto flag = [&options] (const char* key) {
		const auto value = options->find (key);
		return value != options->end () && value->is_boolean () && value->get<bool> ();
	    };
	    const float fps = number ("fps");
	    const int length = static_cast<int> (number ("length"));
	    if (fps <= 0.0f || length <= 0) {
		continue;
	    }
	    std::vector<PropertyAnimation::Curve> curves (ObjectData::CameraPathCurves);
	    const auto vec3 = [&path, &curves] (const char* key, size_t first) {
		const auto value = path.find (key);
		if (value == path.end () || !value->is_object ()) {
		    return;
		}
		for (size_t i = 0; i < 3; i++) {
		    if (const auto keys = value->find ("c" + std::to_string (i)); keys != value->end ()) {
			curves [first + i] = DynamicValueParser::parseCurve (*keys);
		    }
		}
	    };
	    vec3 ("eye", ObjectData::EyeX);
	    vec3 ("center", ObjectData::CenterX);
	    vec3 ("up", ObjectData::UpX);
	    if (const auto zoom = path.find ("zoom"); zoom != path.end ()) {
		curves [ObjectData::Zoom] = DynamicValueParser::parseCurve (*zoom);
	    }
	    if (const auto fov = path.find ("fov"); fov != path.end ()) {
		curves [ObjectData::Fov] = DynamicValueParser::parseCurve (*fov);
	    }
	    const auto mode = options->find ("mode");
	    data.cameraPaths.push_back ({
		.timeline = std::make_shared<PropertyAnimation> (
		    path.value ("name", std::string ()), fps, length,
		    mode != options->end () && mode->is_string () ? mode->get<std::string> () : std::string (),
		    flag ("startpaused"), flag ("wraploop"), std::move (curves)
		),
		.visible = path.user ("visible", project.properties, true),
	    });
	}
    } catch (const std::exception& e) {
	sLog.error ("Cannot load the camera path ", file->get<std::string> (), ": ", e.what ());
    }
}
} // namespace

ObjectUniquePtr ObjectParser::parse (const JSON& it, const Project& project) {
    const auto imageIt = it.find ("image");
    const auto soundIt = it.find ("sound");
    const auto particleIt = it.find ("particle");
    const auto textIt = it.find ("text");
    const auto lightIt = it.find ("light");
    // a shape object (WE's "shape": "quad"; upstream took it for a VolumeLight, which is a light's castvolumetrics)
    const auto shapeIt = it.find ("shape");
    // a camera object ("camera": "default"): its zoom frames the scene (CScene::updateCamera)
    const auto cameraIt = it.find ("camera");
    const bool isCamera = cameraIt != it.end () && cameraIt->is_string ();
    // Only an inline definition or a file path is a particle system; other objects (text
    // objects, for example) can carry a placeholder like "particle": "None".
    const bool hasParticle = particleIt != it.end ()
	&& (particleIt->is_object ()
	    || (particleIt->is_string () && !particleIt->get<std::string> ().empty ()
		&& particleIt->get<std::string> () != "None"));

    // Parse base object data
    // Some particle objects have numeric 'name' fields, so handle type mismatches gracefully
    ObjectData basedata;
    try {
	basedata = ObjectData {
	    .id = it.require<int> ("id", "Object must have an id"),
	    .name = it.require<std::string> ("name", "Object must have a name"),
	    .dependencies = parseDependencies (it),
	    .parent = it.optional<int> ("parent"),
	    .origin = it.user ("origin", project.properties, glm::vec3 (0.0f)),
	    .groupScale = it.user ("scale", project.properties, glm::vec3 (1.0f)),
	    .groupAngles = it.user ("angles", project.properties, glm::vec3 (0.0f)),
	    .groupVisible = it.user ("visible", project.properties, true),
	    .groupParallaxDepth = it.user ("parallaxDepth", project.properties, glm::vec2 (1.0f)),
	    .cameraZoom = isCamera ? it.user ("zoom", project.properties, 1.0f) : nullptr,
	    .solid = it.optional ("solid", true),
	    .attachment = it.optional<std::string> ("attachment"),
	    .sortOrder = it.optional ("sortorder", 0),
	};
    } catch (const std::exception& e) {
	sLog.error ("Error parsing object base data: ", e.what ());
	WPENGINE_HEALTH ("parse_error", { { "message", std::string ("object base data: ") + e.what () } });
	const auto idIt = it.find ("id");
	const auto nameIt = it.find ("name");
	int id = (idIt != it.end () && idIt->is_number ()) ? idIt->get<int> () : -1;
	std::string name = "unknown";
	if (nameIt != it.end ()) {
	    if (nameIt->is_string ()) {
		name = nameIt->get<std::string> ();
	    } else if (nameIt->is_number ()) {
		name = std::to_string (nameIt->get<int> ());
	    }
	}
	basedata = ObjectData {
	    .id = id,
	    .name = name,
	    .dependencies = parseDependencies (it),
	    .parent = it.optional<int> ("parent"),
	    .origin = it.user ("origin", project.properties, glm::vec3 (0.0f)),
	    .groupScale = it.user ("scale", project.properties, glm::vec3 (1.0f)),
	    .groupAngles = it.user ("angles", project.properties, glm::vec3 (0.0f)),
	    .groupVisible = it.user ("visible", project.properties, true),
	    .groupParallaxDepth = it.user ("parallaxDepth", project.properties, glm::vec2 (1.0f)),
	    .cameraZoom = isCamera ? it.user ("zoom", project.properties, 1.0f) : nullptr,
	    .solid = it.optional ("solid", true),
	    .attachment = it.optional<std::string> ("attachment"),
	    .sortOrder = it.optional ("sortorder", 0),
	};
    }

    // WPENGINE_HEALTH: what the parse of this object reports names it
    const WallpaperEngine::Health::Scope healthObject ("object", basedata.id);
    const WallpaperEngine::Health::Scope healthName ("object_name", basedata.name);

    if (isCamera && it.find ("fov") != it.end ()) {
	basedata.cameraFov = it.user ("fov", project.properties, 50.0f);
    }
    if (isCamera) {
	parseCameraPaths (it, project, basedata);
    }

    // a model object: static MDL meshes (an image object has a string `image`, a model one `image: null`)
    if (const auto modelIt = it.find ("model");
	modelIt != it.end () && modelIt->is_string () && (imageIt == it.end () || !imageIt->is_string ())) {
	const auto& animationLayers = it.optional ("animationlayers");
	return std::make_unique<MeshObject> (
	    std::move (basedata),
	    MeshObjectData {
		.file = *modelIt,
		.castShadow = it.user ("castshadow", project.properties, false),
		.animationLayers = animationLayers.has_value () ? parseAnimationLayers (*animationLayers, project)
								: std::vector<ImageAnimationLayerUniquePtr> {},
	    }
	);
    }

    if (imageIt != it.end () && imageIt->is_string ()) {
	return parseImage (it, project, std::move (basedata), *imageIt);
    } else if (soundIt != it.end () && (soundIt->is_array () || soundIt->is_string ())) {
	return parseSound (it, project, std::move (basedata));
    } else if (hasParticle) {
	return parseParticle (it, project, std::move (basedata));
    } else if (textIt != it.end ()) {
	return parseText (it, project, std::move (basedata));
    } else if (lightIt != it.end () && lightIt->is_string ()) {
	return parseLight (it, project, std::move (basedata));
    } else if (shapeIt != it.end () && shapeIt->is_string ()) {
	if (shapeIt->get<std::string> () == "quad") {
	    return parseShape (it, project, std::move (basedata));
	}
	// WE's factory takes any string `shape` (GH 0x1401be650) and its mesh builder only ever builds the quad
	sLog.error ("Shape '", shapeIt->get<std::string> (), "' is not supported");
	WPENGINE_HEALTH ("unsupported", { { "what", "shape object '" + shapeIt->get<std::string> () + "'" } });
    } else if (isCamera) {
	// a camera object: plain object data, read by CScene::updateCamera
    } else {
	if (!it.optional ("solid", false)) {
	    // dump the object for now, might want to change later
	    // TODO: RE-EVALUATE IF THIS MAKES SENSE, THERE'S OBJECTS THAT CONTAIN OTHER OBJECTS AND THUS AREN'T REALLY
	    // ANYTHING SPECIAL
	    sLog.error ("Unknown object type found: ", it.dump ());
	    if (WallpaperEngine::Health::enabled ()) {
		nlohmann::json keys = nlohmann::json::array ();
		for (const auto& [key, value] : it.items ()) {
		    keys.push_back (key);
		}
		WallpaperEngine::Health::report ("unknown_object", { { "keys", keys } });
	    }
	}
    }

    return std::make_unique<Object> (std::move (basedata));
}

LightUniquePtr ObjectParser::parseLight (const JSON& it, const Project& project, ObjectData base) {
    const std::string type = it.optional ("light", std::string ("lpoint"));

    return std::make_unique<Light> (
	std::move (base),
	LightData {
	    .kind = type == "lpoint"	       ? LightData::Kind::Point
		: type == "lspot"	       ? LightData::Kind::Spot
		: type == "ltube"	       ? LightData::Kind::Tube
		: type == "ldirectional" ? LightData::Kind::Directional
					 : LightData::Kind::Other,
	    .type = type,
	    .color = it.color ("color", project.properties, Builders::ColorBuilder::White),
	    .intensity = it.user ("intensity", project.properties, 1.0f),
	    .radius = it.optional ("radius", 1000.0f),
	    .exponent = it.optional ("exponent", 1.0f),
	    .innerCone = it.optional ("innercone", 0.0f),
	    .outerCone = it.optional ("outercone", 45.0f),
	    .castShadow = it.user ("castshadow", project.properties, false),
	    .useCookie = it.user ("usecookie", project.properties, false),
	    .cookie = it.optional ("cookie", std::string ("cookie/flashlight1")),
	    .controlPoint = it.optional ("controlpoint", glm::vec3 (0.0f)),
	    .lightSourceSize = it.optional ("lightsourcesize", 0.0f),
	    .castVolumetrics = it.user ("castvolumetrics", project.properties, false),
	    .density = it.optional ("density", 2.0f),
	    .scattering = it.optional ("volumetricsscattering", 0.5f),
	    .volumetricsExponent = it.optional ("volumetricsexponent", 1.0f),
	}
    );
}

std::vector<int> ObjectParser::parseDependencies (const JSON& it) {
    const auto dependenciesIt = it.find ("dependencies");

    if (dependenciesIt == it.end () || !dependenciesIt->is_array ()) {
	return {};
    }

    std::vector<int> result = {};

    for (const auto& cur : *dependenciesIt) {
	result.push_back (cur);
    }

    return result;
}

SoundUniquePtr ObjectParser::parseSound (const JSON& it, const Project& project, ObjectData base) {
    const auto soundIt = it.require ("sound", "Object must have a sound");
    std::vector<std::string> sounds = {};

    // one file as a string, or a list to pick from (Wallpaper Engine accepts both)
    if (soundIt.is_string ()) {
	sounds.push_back (soundIt);
    } else {
	for (const auto& cur : soundIt) {
	    if (cur.is_string ()) {
		sounds.push_back (cur);
	    }
	}
    }

    return std::make_unique<Sound> (
	std::move (base),
	SoundData {
	    .playbackmode = it.optional<std::string> ("playbackmode"),
	    .sounds = sounds,
	    .volume = it.user ("volume", project.properties, 1.0f),
	    .mintime = it.optional ("mintime", 1.0f),
	    .maxtime = it.optional ("maxtime", 5.0f),
	    .startsilent = it.optional ("startsilent", false),
	}
    );
}

TextUniquePtr ObjectParser::parseText (const JSON& it, const Project& project, ObjectData base) {
    const auto& properties = project.properties;
    const auto& effects = it.optional ("effects");
    const std::string target = "_rt_textLayer_" + std::to_string (base.id);

    // the layer's picture is its laid-out text in its colour, drawn into `target` (CText); the base pass is an image's
    // (genericimage2: × brightness, × alpha), then the effects run on it as on any image (GH 0x14027ce30). WE draws the
    // glyphs with shaders/font (colour, coverage × alpha) into that picture first: the same result
    // (genericimage2 doesn't take g_Color4 here, so the colour is in the texture)
    auto material = std::make_unique<Material> (Material { .filename = target, .passes = {} });
    material->passes.push_back (std::make_unique<MaterialPass> (MaterialPass {
	.blending = BlendingMode_Translucent,
	.cullmode = CullingMode_Disable,
	.depthtest = DepthtestMode_Disabled,
	.depthwrite = DepthwriteMode_Disabled,
	.shader = "genericimage2",
	.textures = { { 0, target } },
	.usertextures = {},
	.combos = {},
	.constants = {},
    }));

    auto model = std::make_unique<ModelStruct> (ModelStruct {
	.filename = target,
	.material = std::move (material),
	.solidlayer = false,
	.fullscreen = false,
	.passthrough = false,
	.autosize = false,
	.nopadding = false,
	.width = std::nullopt,
	.height = std::nullopt,
	.puppet = std::nullopt,
    });

    // `alignment` is the text's own: CText places the quad from the laid-out block (GH 0x14027c600)
    return std::make_unique<Text> (
	std::move (base),
	ImageData {
	    .scale = it.user ("scale", properties, glm::vec3 (1.0f)),
	    .angles = it.user ("angles", properties, glm::vec3 (0.0f)),
	    .visible = it.user ("visible", properties, true),
	    .alpha = it.user ("alpha", properties, 1.0f),
	    .color = it.color ("color", properties, Builders::ColorBuilder::White),
	    .alignment = "center",
	    .size = it.optional ("size", glm::vec2 (0.0f)),
	    .parallaxDepth = it.user ("parallaxDepth", properties, glm::vec2 (1.0f)),
	    .perspective = it.user ("perspective", properties, false),
	    .colorBlendMode = it.user ("colorBlendMode", properties, 0),
	    .brightness = it.user ("brightness", properties, 1.0f),
	    .copyBackground = it.user ("copybackground", properties, true),
	    .clampUVs = it.user ("clampuvs", properties, true),
	    .noInterpolation = it.user ("nointerpolation", properties, false),
	    .model = std::move (model),
	    .effects = effects.has_value () ? parseEffects (*effects, project) : std::vector<ImageEffectUniquePtr> {},
	    .animationLayers = {},
	},
	TextData {
	    .text = it.text ("text", properties),
	    .font = it.optional ("font", std::string ("systemfont_arial")),
	    .pointSize = it.user ("pointsize", properties, 32.0f),
	    .horizontalAlign = it.optional ("horizontalalign", it.optional ("alignment", std::string ("center"))),
	    .verticalAlign = it.optional ("verticalalign", std::string ("center")),
	    .anchor = it.optional ("anchor", std::string ("none")),
	    .padding = it.optional ("padding", glm::vec2 (32.0f)),
	    .spacing = it.optional ("spacing", glm::vec2 (0.0f)),
	    .limitWidth = it.optional ("limitwidth", false),
	    .maxWidth = it.user ("maxwidth", properties, 500.0f),
	    .limitRows = it.optional ("limitrows", false),
	    .maxRows = it.user ("maxrows", properties, 1),
	    .limitUseEllipsis = it.optional ("limituseellipsis", false),
	    .blockAlign = it.optional ("blockalign", false),
	}
    );
}

ImageUniquePtr
ObjectParser::parseImage (const JSON& it, const Project& project, ObjectData base, const std::string& image) {
    const auto& properties = project.properties;
    const auto& effects = it.optional ("effects");
    const auto& animationLayers = it.optional ("animationlayers");

    auto result = std::make_unique<Image> (
	std::move (base),
	ImageData {
	    .scale = it.user ("scale", properties, glm::vec3 (1.0f)),
	    .angles = it.user ("angles", properties, glm::vec3 (0.0f)),
	    .visible = it.user ("visible", properties, true),
	    .alpha = it.user ("alpha", properties, 1.0f),
	    .color = it.color ("color", properties, Builders::ColorBuilder::White),
	    .alignment = it.optional ("horizontalalign", it.optional ("alignment", std::string ("center"))),
	    .size = it.user ("size", properties, glm::vec2 (0.0f))->value->getVec2 (),
	    .parallaxDepth = it.user ("parallaxDepth", properties, glm::vec2 (1.0f)),
	    .perspective = it.user ("perspective", properties, false),
	    .colorBlendMode = it.user ("colorBlendMode", properties, 0),
	    .brightness = it.user ("brightness", properties, 1.0f),
	    .copyBackground = it.user ("copybackground", properties, true),
	    .clampUVs = it.user ("clampuvs", properties, true),
	    .noInterpolation = it.user ("nointerpolation", properties, false),
	    .model = ModelParser::load (project, image),
	    .effects = effects.has_value () ? parseEffects (*effects, project) : std::vector<ImageEffectUniquePtr> {},
	    .animationLayers = animationLayers.has_value () ? parseAnimationLayers (*animationLayers, project)
							    : std::vector<ImageAnimationLayerUniquePtr> {},
	}
    );

    const auto instance = it.optional ("instance");

    if (instance.has_value () && instance->is_object () && !result->model->material->passes.empty ()) {
	auto& firstPass = **result->model->material->passes.begin ();
	const auto instanceTextures = instance->optional ("textures");

	// the instance's slots replace the material's (solidlayer_instance materials hold util/white in slot 0, which
	// detectTexture takes as the layer's picture); its usertextures still sit over them in CPass, a set one winning
	if (instanceTextures.has_value ()) {
	    for (const auto& [index, texture] : TextureParser::parseTextureMap (*instanceTextures)) {
		firstPass.textures.insert_or_assign (index, texture);
	    }
	}

	const auto instanceUserTextures = instance->optional ("usertextures");

	if (instanceUserTextures.has_value ()) {
	    for (const auto& [index, texture] : TextureParser::parseTextureMap (*instanceUserTextures)) {
		firstPass.usertextures.insert_or_assign (index, texture);
	    }
	}
    }

    return result;
}

ImageUniquePtr ObjectParser::parseShape (const JSON& it, const Project& project, ObjectData base) {
    const auto& properties = project.properties;
    const auto& effects = it.optional ("effects");
    const std::string target = "_rt_shape_" + std::to_string (base.id);

    // no picture: the base pass is never drawn (CImage builds only the effects' passes for a shape), it only names
    // the layer's (transparent) texture
    auto material = std::make_unique<Material> (Material { .filename = target, .passes = {} });
    material->passes.push_back (std::make_unique<MaterialPass> (MaterialPass {
	.blending = BlendingMode_Normal,
	.cullmode = CullingMode_Disable,
	.depthtest = DepthtestMode_Disabled,
	.depthwrite = DepthwriteMode_Disabled,
	.shader = "genericimage2",
	.textures = {},
	.usertextures = {},
	.combos = {},
	.constants = {},
    }));
    auto model = std::make_unique<ModelStruct> (ModelStruct {
	.filename = target,
	.material = std::move (material),
	.solidlayer = false,
	.fullscreen = false,
	.passthrough = false,
	.autosize = false,
	.nopadding = false,
	.width = std::nullopt,
	.height = std::nullopt,
	.puppet = std::nullopt,
    });

    auto parsedEffects = effects.has_value () ? parseEffects (*effects, project) : std::vector<ImageEffectUniquePtr> {};
    // every pass of a shape's effects compiles with DIRECTDRAW 1 (GH 0x140285f40 sets combos.DIRECTDRAW in the pass):
    // the stock lightshafts then reads no layer picture and maps the quad's corners back to its unit square
    for (const auto& effect : parsedEffects) {
	const size_t passes = effect->effect != nullptr ? effect->effect->passes.size () : 0;
	while (effect->passOverrides.size () < std::max<size_t> (passes, 1)) {
	    effect->passOverrides.push_back (std::make_unique<ImageEffectPassOverride> (ImageEffectPassOverride {
		.id = -1, .combos = {}, .constants = {}, .textures = {}, .usertextures = {} }));
	}
	for (const auto& pass : effect->passOverrides) {
	    pass->combos.insert_or_assign ("DIRECTDRAW", 1);
	}
    }

    auto result = std::make_unique<Image> (
	std::move (base),
	ImageData {
	    .scale = it.user ("scale", properties, glm::vec3 (1.0f)),
	    .angles = it.user ("angles", properties, glm::vec3 (0.0f)),
	    .visible = it.user ("visible", properties, true),
	    .alpha = it.user ("alpha", properties, 1.0f),
	    .color = it.color ("color", properties, Builders::ColorBuilder::White),
	    .alignment = "center",
	    // the shape's square is the scene's height (GH 0x140285b40: both sides from the scene's ortho height);
	    // CImage sizes it, as the scene knows that height
	    .size = glm::vec2 (0.0f),
	    .parallaxDepth = it.user ("parallaxDepth", properties, glm::vec2 (1.0f)),
	    .perspective = it.user ("perspective", properties, false),
	    .colorBlendMode = it.user ("colorBlendMode", properties, 0),
	    .brightness = it.user ("brightness", properties, 1.0f),
	    .copyBackground = it.user ("copybackground", properties, true),
	    .clampUVs = it.user ("clampuvs", properties, true),
	    .noInterpolation = it.user ("nointerpolation", properties, false),
	    .model = std::move (model),
	    .effects = std::move (parsedEffects),
	    .animationLayers = {},
	    .shape = it.optional ("shape", std::string ("quad")),
	}
    );
    return result;
}

std::vector<ImageEffectUniquePtr> ObjectParser::parseEffects (const JSON& it, const Project& project) {
    if (!it.is_array ()) {
	return {};
    }

    std::vector<ImageEffectUniquePtr> result = {};

    for (const auto& cur : it) {
	result.push_back (parseEffect (cur, project));
    }

    return result;
}

ImageEffectUniquePtr ObjectParser::parseEffect (const JSON& it, const Project& project) {
    const auto& passsOverrides = it.optional ("passes");
    return std::make_unique<ImageEffect> (ImageEffect {
	.id = it.optional<int> ("id", -1),
	.name = it.optional<std::string> ("name", "Effect without name"),
	.visible = it.user ("visible", project.properties, true),
	.passOverrides = passsOverrides.has_value () ? parseEffectPassOverrides (passsOverrides.value (), project)
						     : std::vector<ImageEffectPassOverrideUniquePtr> {},
	.effect = EffectParser::load (project, it.require ("file", "Image effect must have an effect")) });
}

std::vector<ImageEffectPassOverrideUniquePtr>
ObjectParser::parseEffectPassOverrides (const JSON& it, const Project& project) {
    if (!it.is_array ()) {
	return {};
    }

    std::vector<ImageEffectPassOverrideUniquePtr> result = {};

    for (const auto& cur : it) {
	result.push_back (parseEffectPass (cur, project));
    }

    return result;
}

ImageEffectPassOverrideUniquePtr ObjectParser::parseEffectPass (const JSON& it, const Project& project) {
    const auto& combos = it.optional ("combos");
    const auto& textures = it.optional ("textures");
    const auto& constants = it.optional ("constantshadervalues");
    const auto& usertextures = it.optional ("usertextures");

    // TODO: PARSE CONSTANT SHADER VALUES AND FIND REFS?
    return std::make_unique<ImageEffectPassOverride> (ImageEffectPassOverride {
	.id = it.optional<int> ("id", -1),
	.combos = combos.has_value () ? parseComboMap (combos.value ()) : ComboMap {},
	.constants
	= constants.has_value () ? ShaderConstantParser::parse (constants.value (), project) : ShaderConstantMap {},
	.textures = textures.has_value () ? TextureParser::parseTextureMap (textures.value ()) : TextureMap {},
	.usertextures
	= usertextures.has_value () ? TextureParser::parseTextureMap (usertextures.value ()) : TextureMap {},
    });
}

ComboMap ObjectParser::parseComboMap (const JSON& it) {
    if (!it.is_object ()) {
	return {};
    }

    ComboMap result = {};

    for (const auto& cur : it.items ()) {
	result.emplace (cur.key (), cur.value ());
    }

    return result;
}

std::vector<ImageAnimationLayerUniquePtr> ObjectParser::parseAnimationLayers (const JSON& it, const Project& project) {
    if (!it.is_array ()) {
	return {};
    }

    std::vector<ImageAnimationLayerUniquePtr> result = {};

    for (const auto& cur : it.items ()) {
	result.push_back (parseAnimationLayer (cur.value (), project));
    }

    return result;
}

ImageAnimationLayerUniquePtr ObjectParser::parseAnimationLayer (const JSON& it, const Project& project) {
    const auto& properties = project.properties;

    return std::make_unique<ImageAnimationLayer> (ImageAnimationLayer {
	.id = it.require<int> ("id", "Animation layer must have an id"),
	.name = it.optional ("name", std::string ()),
	.rate = it.user ("rate", properties, 1.0f),
	// WE's layer starts visible (flags 1, GH 0x140291d20)
	.visible = it.user ("visible", properties, true),
	.blend = it.user ("blend", properties, 1.0f),
	.animation = it.user ("animation", properties, 0),
	.additive = it.optional ("additive", false),
	.blendIn = it.optional ("blendin", false),
	.blendOut = it.optional ("blendout", false),
	.blendTime = it.optional ("blendtime", 0.5f),
    });
}

ParticleUniquePtr ObjectParser::parseParticle (const JSON& it, const Project& project, ObjectData base) {
    try {
	const auto& properties = project.properties;
	const auto particleIt = it.find ("particle");

	if (particleIt == it.end ()) {
	    sLog.error ("Particle object must have a particle definition");
	    WPENGINE_HEALTH ("parse_error", { { "message", "particle object without a particle definition" } });
	    return std::make_unique<Particle> (
		std::move (base),
		ParticleData {
		    .scale = it.user ("scale", properties, glm::vec3 (1.0f)),
		    .angles = it.user ("angles", properties, glm::vec3 (0.0f)),
		    .visible = it.user ("visible", properties, true),
		    .parallaxDepth = it.user ("parallaxDepth", properties, glm::vec2 (1.0f)),
		    .particleFile = "",
		    .animationMode = "sequence",
		    .sequenceMultiplier = 1.0f,
		    .maxCount = 100,
		    .startTime = 0,
		    .flags = 0,
		    .material = nullptr,
		    .emitters = {},
		    .initializers = {},
		    .operators = {},
		    .renderers = {},
		    .controlPoints = {},
		    .children = {},
		    .instanceOverride = {
		        .enabled = Builders::UserSettingBuilder::fromValue(false),
			.alpha = Builders::UserSettingBuilder::fromValue(1.0f),
			.size = Builders::UserSettingBuilder::fromValue(1.0f),
			.lifetime = Builders::UserSettingBuilder::fromValue(1.0f),
			.rate = Builders::UserSettingBuilder::fromValue(1.0f),
			.speed = Builders::UserSettingBuilder::fromValue(1.0f),
			.count = Builders::UserSettingBuilder::fromValue(1.0f),
			.color = Builders::UserSettingBuilder::fromValue(1.0f),
			.colorn = Builders::UserSettingBuilder::fromValue(1.0f),
		    },
		}
	    );
	}

	std::string particleFile;
	if (particleIt->is_string ()) {
	    particleFile = particleIt->get<std::string> ();
	}

	// Load particle definition from file if it's a string reference
	JSON particleJson = JSON::object ();
	if (!particleFile.empty ()) {
	    try {
		particleJson
		    = WallpaperEngine::Data::JSON::JSON::parse (project.assetLocator->readString (particleFile));
	    } catch (std::runtime_error& e) {
		sLog.error ("Cannot load particle file: ", particleFile, " - ", e.what ());
		WPENGINE_HEALTH ("missing_asset", { { "kind", "particle" }, { "path", particleFile }, { "message", WallpaperEngine::Health::brief (e.what ()) } });
	    }
	} else if (particleIt->is_object ()) {
	    particleJson = *particleIt;
	}

	// Parse emitters (note: field is named "emitter" not "emitters")
	std::vector<ParticleEmitter> emitters;
	const auto emittersIt = particleJson.find ("emitter");
	if (emittersIt != particleJson.end () && emittersIt->is_array ()) {
	    for (const auto& emitter : *emittersIt) {
		emitters.push_back (parseParticleEmitter (emitter));
	    }
	}

	// Parse initializers (note: field is named "initializer" not "initializers")
	std::vector<ParticleInitializerUniquePtr> initializers;
	const auto initializersIt = particleJson.find ("initializer");
	if (initializersIt != particleJson.end () && initializersIt->is_array ()) {
	    for (const auto& initializer : *initializersIt) {
		auto init = parseParticleInitializer (initializer, project.properties);
		if (init) {
		    initializers.push_back (std::move (init));
		}
	    }
	}

	// Parse operators (note: field is named "operator" not "operators")
	std::vector<ParticleOperatorUniquePtr> operators;
	const auto operatorsIt = particleJson.find ("operator");
	if (operatorsIt != particleJson.end () && operatorsIt->is_array ()) {
	    for (const auto& op : *operatorsIt) {
		auto oper = parseParticleOperator (op, project.properties);
		if (oper) {
		    operators.push_back (std::move (oper));
		}
	    }
	}

	// Parse renderers (note: field is named "renderer" not "renderers")
	std::vector<ParticleRenderer> renderers;
	const auto renderersIt = particleJson.find ("renderer");
	if (renderersIt != particleJson.end () && renderersIt->is_array ()) {
	    for (const auto& renderer : *renderersIt) {
		renderers.push_back (parseParticleRenderer (renderer));
	    }
	}

	// Add default sprite renderer if none specified
	if (renderers.empty ()) {
	    renderers.push_back (
		ParticleRenderer {
		    .name = "sprite",
		    .length = 0.05f,
		    .maxLength = 10.0f,
		    .minLength = 0.0f,
		    .subdivision = 1.0f,
		    .segments = 4.0f,
		    .uvScale = 1.0f,
		    .uvScrolling = false,
		    .uvSmoothing = true,
		    .fadeAlpha = false,
		    .fadeSize = false,
		}
	    );
	}

	// Parse control points (note: field is named "controlpoint" not "controlpoints")
	std::vector<ParticleControlPoint> controlPoints;
	const auto controlPointsIt = particleJson.find ("controlpoint");
	if (controlPointsIt != particleJson.end () && controlPointsIt->is_array ()) {
	    for (const auto& cp : *controlPointsIt) {
		controlPoints.push_back (parseParticleControlPoint (cp));
	    }
	}

	// Parse children
	std::vector<ParticleChild> children;
	const auto childrenIt = particleJson.optional ("children");
	if (childrenIt.has_value () && childrenIt->is_array ()) {
	    for (const auto& child : *childrenIt) {
		children.push_back (parseParticleChild (child, project, it, base));
	    }
	}

	// Parse instance override
	ParticleInstanceOverride instanceOverride = {
	    .enabled = Builders::UserSettingBuilder::fromValue (false),
	    .alpha = Builders::UserSettingBuilder::fromValue (1.0f),
	    .size = Builders::UserSettingBuilder::fromValue (1.0f),
	    .lifetime = Builders::UserSettingBuilder::fromValue (1.0f),
	    .rate = Builders::UserSettingBuilder::fromValue (1.0f),
	    .speed = Builders::UserSettingBuilder::fromValue (1.0f),
	    .count = Builders::UserSettingBuilder::fromValue (1.0f),
	    .color = Builders::UserSettingBuilder::fromValue (1.0f),
	    .colorn = Builders::UserSettingBuilder::fromValue (1.0f),
	    .brightness = Builders::UserSettingBuilder::fromValue (1.0f),
	};
	const auto instanceOverrideIt = it.optional ("instanceoverride");
	if (instanceOverrideIt.has_value ()) {
	    instanceOverride = parseParticleInstanceOverride (*instanceOverrideIt, project.properties);
	}

	// Parse material - particles reference materials directly, not models
	ModelUniquePtr material = nullptr;
	const auto materialIt = particleJson.find ("material");
	if (materialIt != particleJson.end () && materialIt->is_string ()) {
	    try {
		std::string materialPath = materialIt->get<std::string> ();

		// Particle materials are stored as just material definitions, not model files
		// So we need to wrap them in a model structure
		auto mat = MaterialParser::load (project, materialPath);

		material = std::make_unique<ModelStruct> (ModelStruct {
		    .filename = materialPath,
		    .material = std::move (mat),
		    .solidlayer = false,
		    .fullscreen = false,
		    .passthrough = false,
		    .autosize = false,
		    .nopadding = false,
		    .width = std::nullopt,
		    .height = std::nullopt,
		    .puppet = std::nullopt,
		});
	    } catch (std::runtime_error& e) {
		sLog.error ("Cannot load particle material: ", materialIt->get<std::string> (), " - ", e.what ());
		WPENGINE_HEALTH ("missing_asset", { { "kind", "material" }, { "path", materialIt->get<std::string> () }, { "message", WallpaperEngine::Health::brief (e.what ()) } });
	    }
	}

	// Parse string fields safely
	std::string animationMode = "sequence";
	const auto animModeIt = particleJson.find ("animationmode");
	if (animModeIt != particleJson.end () && animModeIt->is_string ()) {
	    animationMode = animModeIt->get<std::string> ();
	}

	// Parse numeric fields safely
	float sequenceMultiplier = 1.0f;
	uint32_t maxCount = 100;
	float startTime = 0.0f;
	uint32_t flags = 0;

	const auto seqMultIt = particleJson.find ("sequencemultiplier");
	if (seqMultIt != particleJson.end () && seqMultIt->is_number ()) {
	    sequenceMultiplier = seqMultIt->get<float> ();
	}

	const auto maxCountIt = particleJson.find ("maxcount");
	if (maxCountIt != particleJson.end () && maxCountIt->is_number ()) {
	    maxCount = maxCountIt->get<uint32_t> ();
	}

	const auto startTimeIt = particleJson.find ("starttime");
	if (startTimeIt != particleJson.end () && startTimeIt->is_number ()) {
	    startTime = startTimeIt->get<float> ();
	}

	const auto flagsIt = particleJson.find ("flags");
	if (flagsIt != particleJson.end () && flagsIt->is_number ()) {
	    flags = flagsIt->get<uint32_t> ();
	}

	return std::make_unique<Particle> (
	    std::move (base),
	    ParticleData {
		.scale = it.user ("scale", properties, glm::vec3 (1.0f)),
		.angles = it.user ("angles", properties, glm::vec3 (0.0f)),
		.visible = it.user ("visible", properties, true),
		.parallaxDepth = it.user ("parallaxDepth", properties, glm::vec2 (1.0f)),
		.particleFile = particleFile,
		.animationMode = animationMode,
		.sequenceMultiplier = sequenceMultiplier,
		.maxCount = maxCount,
		.startTime = startTime,
		.flags = flags,
		.material = std::move (material),
		.emitters = std::move (emitters),
		.initializers = std::move (initializers),
		.operators = std::move (operators),
		.renderers = std::move (renderers),
		.controlPoints = std::move (controlPoints),
		.children = std::move (children),
		.instanceOverride = std::move (instanceOverride),
	    }
	);
    } catch (nlohmann::json::exception& e) {
	sLog.error ("Error parsing particle '", base.name, "': ", e.what ());
	WPENGINE_HEALTH ("parse_error", { { "message", std::string ("particle: ") + e.what () } });
	sLog.error ("Particle JSON: ", it.dump ());
	throw;
    }
}

ParticleEmitter ObjectParser::parseParticleEmitter (const JSON& it) {
    // Parse string name safely
    std::string name;
    const auto nameIt = it.find ("name");
    if (nameIt != it.end () && nameIt->is_string ()) {
	name = nameIt->get<std::string> ();
    }

    // Helper lambda to parse vec3 fields that might be strings, arrays, single numbers, or missing
    auto parseVec3 = [&] (const char* fieldName, const glm::vec3& defaultValue) -> glm::vec3 {
	const auto fieldIt = it.find (fieldName);
	if (fieldIt == it.end ()) {
	    return defaultValue;
	}
	if (fieldIt->is_string ()) {
	    return it.optional (fieldName, defaultValue);
	}
	if (fieldIt->is_number ()) {
	    // Single number - use for all components (common for distancemax/distancemin)
	    float val = fieldIt->get<float> ();
	    return glm::vec3 (val, val, val);
	}
	if (fieldIt->is_array () && fieldIt->size () >= 3) {
	    return glm::vec3 ((*fieldIt)[0].get<float> (), (*fieldIt)[1].get<float> (), (*fieldIt)[2].get<float> ());
	}
	return defaultValue;
    };

    auto parseIVec3 = [&] (const char* fieldName, const glm::ivec3& defaultValue) -> glm::ivec3 {
	const auto fieldIt = it.find (fieldName);
	if (fieldIt == it.end ()) {
	    return defaultValue;
	}
	if (fieldIt->is_array () && fieldIt->size () >= 3) {
	    return glm::ivec3 ((*fieldIt)[0].get<int> (), (*fieldIt)[1].get<int> (), (*fieldIt)[2].get<int> ());
	}
	return defaultValue;
    };

    auto parseVec2 = [&] (const char* fieldName, const glm::vec2& defaultValue) -> glm::vec2 {
	const auto fieldIt = it.find (fieldName);
	if (fieldIt == it.end ()) {
	    return defaultValue;
	}
	if (fieldIt->is_string ()) {
	    return it.optional (fieldName, defaultValue);
	}
	if (fieldIt->is_array () && fieldIt->size () >= 2) {
	    return glm::vec2 ((*fieldIt)[0].get<float> (), (*fieldIt)[1].get<float> ());
	}
	return defaultValue;
    };

    try {
	return ParticleEmitter {
	    .id = it.optional ("id", -1),
	    .name = name,
	    .directions = parseVec3 ("directions", glm::vec3 (1.0f, 1.0f, 0.0f)),
	    .distanceMin = parseVec3 ("distancemin", glm::vec3 (0.0f, 0.0f, 0.0f)),
	    .distanceMax = parseVec3 ("distancemax", glm::vec3 (256.0f, 256.0f, 0.0f)),
	    .origin = parseVec3 ("origin", glm::vec3 (0.0f)),
	    .sign = parseIVec3 ("sign", glm::ivec3 (0)),
	    .instantaneous = it.optional ("instantaneous", 0u),
	    .speedMin = it.optional ("speedmin", 0.0f),
	    .speedMax = it.optional ("speedmax", 0.0f),
	    .rate = it.optional ("rate", 10.0f),
	    .controlPoint = it.optional ("controlpoint", 0),
	    .flags = it.optional ("flags", 0u),
	    .cone = it.optional ("cone", 0.0f),
	    .delay = it.optional ("delay", 0.0f),
	    .duration = it.optional ("duration", 0.0f),
	    .audioProcessingBounds = parseVec2 ("audioprocessingbounds", glm::vec2 (0.8f, 1.0f)),
	    .audioProcessingExponent = it.optional ("audioprocessingexponent", 2.0f),
	    .audioProcessingFrequencyStart = it.optional ("audioprocessingfrequencystart", 0),
	    .audioProcessingFrequencyEnd = it.optional ("audioprocessingfrequencyend", 1),
	    .audioProcessingMode = it.optional ("audioprocessingmode", 0),
	    .minPeriodicDelay = it.optional ("minperiodicdelay", 1.0f),
	    .maxPeriodicDelay = it.optional ("maxperiodicdelay", 2.0f),
	    .minPeriodicDuration = it.optional ("minperiodicduration", 2.0f),
	    .maxPeriodicDuration = it.optional ("maxperiodicduration", 3.0f),
	};
    } catch (nlohmann::json::exception& e) {
	sLog.error ("Error parsing emitter: ", e.what ());
	WPENGINE_HEALTH ("parse_error", { { "message", std::string ("particle emitter: ") + e.what () } });
	sLog.error ("Emitter JSON: ", it.dump ());
	throw;
    }
}

ParticleInitializerUniquePtr ObjectParser::parseParticleInitializer (const JSON& it, const Properties& properties) {
    std::string name = it.optional<std::string> ("name", "");

    if (name == "colorrandom") {
	return std::make_unique<ColorRandomInitializer> (
	    it.colorBytes ("min", properties, Builders::ColorBuilder::Black),
	    it.colorBytes ("max", properties, Builders::ColorBuilder::White), it.user ("exponent", properties, 1.0f)
	);
    } else if (name == "sizerandom") {
	return std::make_unique<SizeRandomInitializer> (
	    it.user ("min", properties, 0.0f), it.user ("max", properties, 20.0f),
	    it.user ("exponent", properties, 1.0f)
	);
    } else if (name == "alpharandom") {
	return std::make_unique<AlphaRandomInitializer> (
	    it.user ("min", properties, 0.05f), it.user ("max", properties, 1.0f),
	    it.user ("exponent", properties, 1.0f)
	);
    } else if (name == "lifetimerandom") {
	return std::make_unique<LifetimeRandomInitializer> (
	    it.user ("min", properties, 0.0f), it.user ("max", properties, 1.0f),
	    it.user ("exponent", properties, 1.0f)
	);
    } else if (name == "velocityrandom") {
	return std::make_unique<VelocityRandomInitializer> (
	    it.user ("min", properties, glm::vec3 (-32.0f)), it.user ("max", properties, glm::vec3 (32.0f)),
	    it.user ("exponent", properties, 1.0f)
	);
    } else if (name == "rotationrandom") {
	return std::make_unique<RotationRandomInitializer> (
	    it.user ("min", properties, glm::vec3 (0.0f)),
	    it.user ("max", properties, glm::vec3 (0.0f, 0.0f, glm::two_pi<float> ())),
	    it.user ("exponent", properties, 1.0f)
	);
    } else if (name == "angularvelocityrandom") {
	return std::make_unique<AngularVelocityRandomInitializer> (
	    it.user ("min", properties, glm::vec3 (0.0f, 0.0f, -5.0f)),
	    it.user ("max", properties, glm::vec3 (0.0f, 0.0f, 5.0f)), it.user ("exponent", properties, 1.0f)
	);
    } else if (name == "turbulentvelocityrandom") {
	return std::make_unique<TurbulentVelocityRandomInitializer> (
	    it.user ("speedmin", properties, 100.0f), it.user ("speedmax", properties, 250.0f),
	    it.user ("scale", properties, 1.0f), it.user ("offset", properties, 0.0f),
	    it.user ("forward", properties, glm::vec3 (0.0f, 1.0f, 0.0f)), it.user ("timescale", properties, 1.0f),
	    it.user ("phasemin", properties, 0.0f), it.user ("phasemax", properties, 0.1f),
	    it.user ("right", properties, glm::vec3 (0.0f, 0.0f, 1.0f))
	);
    } else if (name == "mapsequencearoundcontrolpoint") {
	// WE's defaults (GH 0x1401e8c90) are bounds "0 1", limitbehavior "repeat", axis "0 0 1": the sequence
	// around the whole circle, wrapping, in the xy plane — what this initializer does. The library uses only
	// them (2288455459, 3233141951, 3413117423); another value isn't decoded (its runtime is in the operator
	// interpreter): reported, drawn as the default
	{
	    const glm::vec2 bounds = it.optional ("bounds", glm::vec2 (0.0f, 1.0f));
	    const std::string limit = it.optional<std::string> ("limitbehavior", "repeat");
	    const glm::vec3 axis = it.optional ("axis", glm::vec3 (0.0f, 0.0f, 1.0f));
	    if (bounds != glm::vec2 (0.0f, 1.0f) || limit != "repeat" || axis != glm::vec3 (0.0f, 0.0f, 1.0f)) {
		WPENGINE_HEALTH ("unsupported", { { "what", "particle initializer mapsequencearoundcontrolpoint: bounds / "
							   "limitbehavior / axis other than WE's defaults (drawn as the defaults)" } });
	    }
	}
	return std::make_unique<MapSequenceAroundControlPointInitializer> (
	    it.user ("controlpoint", properties, 0), it.user ("count", properties, 1),
	    it.user ("speedmin", properties, glm::vec3 (0.0f)), it.user ("speedmax", properties, glm::vec3 (100.0f))
	);
    }

    // F6: the stock presets' initializers (their runtime in CParticle::createGenericInitializer)
    for (const char* generic : { "hsvcolorrandom", "colorlist", "positionoffsetrandom", "remapinitialvalue",
				 "inheritcontrolpointvelocity", "inheritinitialvaluefromevent",
				 "mapsequencebetweencontrolpoints" }) {
	if (name == generic) {
	    return std::make_unique<GenericParticleInitializer> (name, nlohmann::json::parse (it.dump ()));
	}
    }

    WPENGINE_HEALTH ("unsupported", { { "what", "particle initializer " + (name.empty () ? std::string ("(unnamed)") : name) } });
    return nullptr;
}

ParticleOperatorUniquePtr ObjectParser::parseParticleOperator (const JSON& it, const Properties& properties) {
    std::string name = it.optional<std::string> ("name", "");

    if (name == "movement") {
	return std::make_unique<MovementOperator> (
	    it.user ("drag", properties, 0.0f), it.user ("gravity", properties, glm::vec3 (0.0f))
	);
    } else if (name == "angularmovement") {
	return std::make_unique<AngularMovementOperator> (
	    it.user ("drag", properties, 0.0f), it.user ("force", properties, glm::vec3 (0.0f))
	);
    } else if (name == "alphafade") {
	return std::make_unique<AlphaFadeOperator> (
	    it.user ("fadeintime", properties, 0.5f), it.user ("fadeouttime", properties, 0.5f)
	);
    } else if (name == "sizechange") {
	return std::make_unique<SizeChangeOperator> (
	    it.user ("starttime", properties, 0.0f), it.user ("endtime", properties, 1.0f),
	    it.user ("startvalue", properties, 1.0f), it.user ("endvalue", properties, 0.0f)
	);
    } else if (name == "alphachange") {
	return std::make_unique<AlphaChangeOperator> (
	    it.user ("starttime", properties, 0.0f), it.user ("endtime", properties, 1.0f),
	    it.user ("startvalue", properties, 1.0f), it.user ("endvalue", properties, 0.0f)
	);
    } else if (name == "colorchange") {
	return std::make_unique<ColorChangeOperator> (
	    it.user ("starttime", properties, 0.0f), it.user ("endtime", properties, 1.0f),
	    it.user ("startvalue", properties, glm::vec3 (1.0f)), it.user ("endvalue", properties, glm::vec3 (1.0f))
	);
    } else if (name == "turbulence") {
	return std::make_unique<TurbulenceOperator> (
	    it.user ("scale", properties, 0.005f), it.user ("speedmin", properties, 500.0f),
	    it.user ("speedmax", properties, 1000.0f), it.user ("timescale", properties, 0.01f),
	    it.user ("mask", properties, glm::vec3 (1.0f, 1.0f, 0.0f)), it.user ("phasemin", properties, 0.0f),
	    it.user ("phasemax", properties, 0.0f), it.user ("audioprocessingmode", properties, 0),
	    it.user ("audioprocessingbounds", properties, glm::vec2 (0.0f, 1.0f)),
	    it.user ("audioprocessingexponent", properties, 1.0f),
	    it.user ("audioprocessingfrequencystart", properties, 0),
	    it.user ("audioprocessingfrequencyend", properties, 15)
	);
    } else if (name == "vortex" || name == "vortex_v2") {
	auto vortex = std::make_unique<VortexOperator> (
	    it.optional ("controlpoint", 0),
	    it.optional ("flags", 0), // 1 = infinite axis, 2 = maintain distance, 4 = ring shape
	    it.user ("axis", properties, glm::vec3 (0.0f, 0.0f, 1.0f)),
	    it.user ("offset", properties, glm::vec3 (0.0f)), it.user ("distanceinner", properties, 500.0f),
	    it.user ("distanceouter", properties, 650.0f), it.user ("speedinner", properties, 2500.0f),
	    it.user ("speedouter", properties, 0.0f), it.user ("centerforce", properties, 1.0f),
	    it.user ("ringradius", properties, 300.0f), it.user ("ringwidth", properties, 50.0f),
	    it.user ("ringpulldistance", properties, 50.0f), it.user ("ringpullforce", properties, 10.0f),
	    it.user ("audioprocessingmode", properties, 0),
	    it.user ("audioprocessingbounds", properties, glm::vec2 (0.0f, 1.0f))
	);
	vortex->v2 = name == "vortex_v2";
	return vortex;
    } else if (name == "controlpointattract") {
	// WE's keys and defaults (GH 0x1401eb290, parser 0x1401fa6a1): `offset`, not `origin`; the full threshold
	return std::make_unique<ControlPointAttractOperator> (
	    std::clamp (it.optional ("controlpoint", 0), 0, 7), it.optional ("flags", 0),
	    it.user ("offset", properties, glm::vec3 (0.0f)), it.user ("scale", properties, 100.0f),
	    it.user ("threshold", properties, 1000.0f), it.user ("deletethreshold", properties, 0.0f)
	);
    } else if (name == "oscillatealpha") {
	return std::make_unique<OscillateAlphaOperator> (
	    it.user ("frequencymin", properties, 0.0f), it.user ("frequencymax", properties, 10.0f),
	    it.user ("scalemin", properties, 0.0f), it.user ("scalemax", properties, 1.0f),
	    it.user ("phasemin", properties, 0.0f), it.user ("phasemax", properties, glm::two_pi<float> ())
	);
    } else if (name == "oscillatesize") {
	return std::make_unique<OscillateSizeOperator> (
	    it.user ("frequencymin", properties, 0.0f), it.user ("frequencymax", properties, 10.0f),
	    it.user ("scalemin", properties, 0.8f), it.user ("scalemax", properties, 1.2f),
	    it.user ("phasemin", properties, 0.0f), it.user ("phasemax", properties, glm::two_pi<float> ())
	);
    } else if (name == "oscillateposition") {
	return std::make_unique<OscillatePositionOperator> (
	    it.user ("frequencymin", properties, 0.0f), it.user ("frequencymax", properties, 5.0f),
	    it.user ("scalemin", properties, 0.0f), it.user ("scalemax", properties, 10.0f),
	    it.user ("phasemin", properties, 0.0f), it.user ("phasemax", properties, glm::two_pi<float> ()),
	    it.user ("mask", properties, glm::vec3 (1.0f, 1.0f, 0.0f))
	);
    }

    // F6: the stock presets' operators (their runtime in CParticle::createGenericOperator). collisionmodel needs a
    // model's triangles: parsed, reported, not run
    for (const char* generic : { "maintaindistancetocontrolpoint", "maintaindistancebetweencontrolpoints",
				 "reducemovementnearcontrolpoint", "boids", "capvelocity", "remapvalue",
				 "inheritvaluefromevent", "collisionplane", "collisionsphere", "collisionbox",
				 "collisionbounds", "collisionquad", "collisionmodel" }) {
	if (name == generic) {
	    if (name == "collisionmodel") {
		WPENGINE_HEALTH ("unsupported", { { "what", "particle operator collisionmodel (not run)" } });
	    }
	    return std::make_unique<GenericParticleOperator> (name, nlohmann::json::parse (it.dump ()));
	}
    }

    WPENGINE_HEALTH ("unsupported", { { "what", "particle operator " + (name.empty () ? std::string ("(unnamed)") : name) } });
    return nullptr;
}

ParticleRenderer ObjectParser::parseParticleRenderer (const JSON& it) {
    std::string name = "sprite";
    const auto nameIt = it.find ("name");
    if (nameIt != it.end () && nameIt->is_string ()) {
	name = nameIt->get<std::string> ();
    }

    if (name != "sprite" && name != "spritetrail" && name != "rope" && name != "ropetrail") {
	WPENGINE_HEALTH ("unsupported", { { "what", "particle renderer " + name + " (drawn as sprite)" } });
    }

    // Renderer-type-specific defaults
    float subdivisionDefault = (name == "rope") ? 4.0f : 1.0f;
    float lengthDefault = (name == "ropetrail") ? 1.0f : 0.05f;

    // a sprite's orientation (WE's parser GH 0x1401efc50): `orientation` screen / upright / fixed (anything else is
    // screen), `axis` (default "0 0 0", which is WE's y axis), normalised, and the in-plane up of a fixed quad
    // b = axis × t with t = normalize (y × axis) (along x when the axis is y itself), `flags` (as WE's asUInt, bit 0)
    const std::string orientation = it.optional<std::string> ("orientation", "screen");
    glm::vec3 axis = it.optional ("axis", glm::vec3 (0.0f));
    glm::vec3 axisUp;
    if (axis == glm::vec3 (0.0f)) {
	axis = glm::vec3 (0.0f, 1.0f, 0.0f);
    } else {
	axis = glm::normalize (axis);
    }
    if (axis.x == 0.0f && axis.z == 0.0f) {
	axisUp = glm::vec3 (0.0f, 0.0f, -1.0f); // WE's constant, either sign of y
    } else {
	const glm::vec3 t = glm::normalize (glm::vec3 (axis.z, 0.0f, -axis.x));
	axisUp = glm::normalize (glm::cross (axis, t));
    }
    int flags = 0;
    if (const auto flagsIt = it.find ("flags"); flagsIt != it.end () && flagsIt->is_number ()) {
	flags = flagsIt->is_number_float () ? static_cast<int> (flagsIt->get<double> ()) : flagsIt->get<int> ();
    }

    return ParticleRenderer {
	.name = name,
	.length = it.optional ("length", lengthDefault),
	.maxLength = it.optional ("maxlength", 10.0f),
	.minLength = it.optional ("minlength", 0.0f),
	.subdivision = it.optional ("subdivision", subdivisionDefault),
	.segments = it.optional ("segments", 4.0f),
	.uvScale = it.optional ("uvscale", 1.0f),
	.uvScrolling = it.optional ("uvscrolling", false),
	.uvSmoothing = it.optional ("uvsmoothing", true),
	.fadeAlpha = it.optional ("fadealpha", false),
	.fadeSize = it.optional ("fadesize", false),
	.orientation = orientation == "upright" ? 1 : orientation == "fixed" ? 2 : 0,
	.axis = axis,
	.axisUp = axisUp,
	.worldSpace = (flags & 1) != 0,
    };
}

ParticleControlPoint ObjectParser::parseParticleControlPoint (const JSON& it) {
    // Parse offset - can be string "x y z" or array [x,y,z]
    glm::vec3 offset (0.0f);
    const auto offsetIt = it.find ("offset");
    if (offsetIt != it.end ()) {
	if (offsetIt->is_string ()) {
	    // Parse string format "x y z"
	    std::string offsetStr = offsetIt->get<std::string> ();
	    std::istringstream iss (offsetStr);
	    iss >> offset.x >> offset.y >> offset.z;
	} else {
	    // Try parsing as vec3 directly
	    try {
		offset = it.optional ("offset", glm::vec3 (0.0f));
	    } catch (...) {
		offset = glm::vec3 (0.0f);
	    }
	}
    }

    return ParticleControlPoint {
	.id = it.optional ("id", -1),
	.flags = it.optional ("flags", 0u),
	.offset = offset,
	.lockToPointer = it.optional ("locktopointer", false),
    };
}

ParticleChild ObjectParser::parseParticleChild (const JSON& it, const Project& project, const JSON& object,
					       const ObjectData& base) {
    // WE's child keys and defaults (GH 0x1401eec40; read at parser 0x1401fe592): the file is `name`
    std::string name = "";
    const auto nameIt = it.find ("name");
    if (nameIt != it.end () && nameIt->is_string ()) {
	name = nameIt->get<std::string> ();
    }
    std::string particleFile = name;
    const auto particleIt = it.find ("particle");
    if (particleIt != it.end () && particleIt->is_string ()) {
	particleFile = particleIt->get<std::string> ();
    }

    std::string type = "static";
    const auto typeIt = it.find ("type");
    if (typeIt != it.end () && typeIt->is_string ()) {
	type = typeIt->get<std::string> ();
    }

    // Helper lambda to parse vec3 fields that might be strings, arrays, single numbers, or missing
    auto parseVec3 = [&] (const char* fieldName, const glm::vec3& defaultValue) -> glm::vec3 {
	const auto fieldIt = it.find (fieldName);
	if (fieldIt == it.end ()) {
	    return defaultValue;
	}
	if (fieldIt->is_string ()) {
	    return it.optional (fieldName, defaultValue);
	}
	if (fieldIt->is_number ()) {
	    // Single number - use for all components
	    float val = fieldIt->get<float> ();
	    return glm::vec3 (val, val, val);
	}
	if (fieldIt->is_array () && fieldIt->size () >= 3) {
	    return glm::vec3 ((*fieldIt)[0].get<float> (), (*fieldIt)[1].get<float> (), (*fieldIt)[2].get<float> ());
	}
	return defaultValue;
    };

    // the child system itself: a particle object of the parent's id with the same instance overrides (WE's children
    // share the object's override table: GH 0x140251f70 patches them from it), at the parent's place. A cycle of
    // children is cut at depth 4
    std::shared_ptr<Particle> particle;
    static thread_local int depth = 0;
    if (!particleFile.empty () && depth < 4) {
	JSON childObject = JSON::object ();
	childObject["particle"] = particleFile;
	const auto overrideIt = object.find ("instanceoverride");
	if (overrideIt != object.end ()) {
	    childObject["instanceoverride"] = *overrideIt;
	}
	ObjectData childBase {
	    .id = base.id,
	    .name = base.name + "/" + particleFile,
	    .dependencies = {},
	    .parent = std::nullopt,
	    .origin = Builders::UserSettingBuilder::fromValue (glm::vec3 (0.0f)),
	    .groupScale = Builders::UserSettingBuilder::fromValue (glm::vec3 (1.0f)),
	    .groupAngles = Builders::UserSettingBuilder::fromValue (glm::vec3 (0.0f)),
	    .groupVisible = Builders::UserSettingBuilder::fromValue (true),
	    .groupParallaxDepth = Builders::UserSettingBuilder::fromValue (glm::vec2 (1.0f)),
	    .cameraZoom = nullptr,
	    .solid = false,
	};
	depth++;
	try {
	    auto parsed = parseParticle (childObject, project, std::move (childBase));
	    if (parsed != nullptr && parsed->material != nullptr && parsed->material->material != nullptr) {
		particle = std::shared_ptr<Particle> (std::move (parsed));
	    }
	} catch (const std::exception& e) {
	    sLog.error ("Cannot load child particle system ", particleFile, ": ", e.what ());
	    WPENGINE_HEALTH ("missing_asset", { { "kind", "particle" }, { "path", particleFile }, { "message", "child system: " + WallpaperEngine::Health::brief (e.what ()) } });
	}
	depth--;
    }

    return ParticleChild {
	.type = type,
	.name = name,
	.maxCount = it.optional ("maxcount", 10),
	.controlPointStartIndex = it.optional ("controlpointstartindex", 0),
	.probability = it.optional ("probability", 1.0f),
	.angles = parseVec3 ("angles", glm::vec3 (0.0f)),
	.origin = parseVec3 ("origin", glm::vec3 (0.0f)),
	.scale = parseVec3 ("scale", glm::vec3 (1.0f)),
	.particleFile = particleFile,
	.particle = std::move (particle),
    };
}

ParticleInstanceOverride ObjectParser::parseParticleInstanceOverride (const JSON& it, const Properties& properties) {
    const bool colornSet = it.find ("colorn") != it.end ();
    std::array<UserSettingUniquePtr, 8> controlPoints {};
    for (int i = 0; i < 8; i++) {
	const std::string key = "controlpoint" + std::to_string (i);
	if (it.find (key) != it.end ()) {
	    controlPoints[i] = it.user (key, properties, glm::vec3 (0.0f));
	}
    }
    return ParticleInstanceOverride {
	.enabled = it.user ("enabled", properties, true),
	.alpha = it.user ("alpha", properties, 1.0f),
	.size = it.user ("size", properties, 1.0f),
	.lifetime = it.user ("lifetime", properties, 1.0f),
	.rate = it.user ("rate", properties, 1.0f),
	.speed = it.user ("speed", properties, 1.0f),
	.count = it.user ("count", properties, 1.0f),
	.color = it.user ("color", properties, glm::vec3 (1.0f)),
	.colorn = it.user ("colorn", properties, glm::vec3 (1.0f)),
	.brightness = it.user ("brightness", properties, 1.0f),
	.colornSet = colornSet,
	.controlPoint = std::move (controlPoints),
    };
}
