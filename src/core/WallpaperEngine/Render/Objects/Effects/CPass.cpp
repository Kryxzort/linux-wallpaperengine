#include "CPass.h"
#include "WallpaperEngine/Health.h"
#include "WallpaperEngine/Timing.h"

#include "WallpaperEngine/Context.h"

#include <algorithm>
#include <cctype>
#include <memory>
#include <ranges>
#include <sstream>
#include <utility>

#include "WallpaperEngine/Audio/PlaybackRecorder.h"

#include "WallpaperEngine/Render/Helpers/ContextAware.h"

#include "WallpaperEngine/Data/Model/Effect.h"
#include "WallpaperEngine/Data/Model/Material.h"
#include "WallpaperEngine/Data/Model/Property.h"

#include "WallpaperEngine/Render/CFBO.h"
#include "WallpaperEngine/Render/CTexture.h"
#include "WallpaperEngine/Render/Objects/CImage.h"

#include "WallpaperEngine/Render/Shaders/Variables/ShaderVariable.h"
#include "WallpaperEngine/Render/Shaders/Variables/ShaderVariableFloat.h"
#include "WallpaperEngine/Render/Shaders/Variables/ShaderVariableInteger.h"
#include "WallpaperEngine/Render/Shaders/Variables/ShaderVariableVector2.h"
#include "WallpaperEngine/Render/Shaders/Variables/ShaderVariableVector3.h"
#include "WallpaperEngine/Render/Shaders/Variables/ShaderVariableVector4.h"

#include "WallpaperEngine/Logging/Log.h"

using namespace WallpaperEngine;
using namespace WallpaperEngine::Render;
using namespace WallpaperEngine::Render::Objects;

using namespace WallpaperEngine::Render::Shaders::Variables;
using namespace WallpaperEngine::Render::Objects::Effects;

const TextureMap DEFAULT_BINDS = {};
const ImageEffectPassOverride DEFAULT_OVERRIDE = {};

namespace {
std::string textureSizeLabel (const std::shared_ptr<const TextureProvider>& texture) {
    if (texture == nullptr) {
	return "<null>";
    }

    return std::to_string (texture->getRealWidth ()) + "x" + std::to_string (texture->getRealHeight ());
}
}

CPass::CPass (
    CRenderable& renderable, std::shared_ptr<const FBOProvider> fboProvider, const MaterialPass& pass,
    std::optional<std::reference_wrapper<const ImageEffectPassOverride>> override,
    std::optional<std::reference_wrapper<const TextureMap>> binds,
    std::optional<std::reference_wrapper<std::string>> target, bool effectPass
) :
    Helpers::ContextAware (renderable), m_renderable (renderable), m_fboProvider (std::move (fboProvider)),
    m_pass (pass), m_binds (binds.has_value () ? binds.value ().get () : DEFAULT_BINDS),
    m_override (override.has_value () ? override.value ().get () : DEFAULT_OVERRIDE), m_target (target),
    m_effectPass (effectPass), m_blendingmode (pass.blending), m_vao (GL_NONE) {
    this->setupShaders ();
    glGenVertexArrays (1, &m_vao);

    // a pick made while the scene plays reaches the slot on the next render: Wallpaper Engine applies a picked image or
    // video at once. Only the flag is set here, on the host's thread: the textures change where GL is current
    const auto& properties = this->m_renderable.getScene ().getScene ().project.properties;
    std::vector<std::string> listened;
    for (const auto& slot : this->m_userTextureSlots) {
	if (std::ranges::find (listened, slot.property) != listened.end ()) {
	    continue;
	}
	listened.push_back (slot.property);
	if (const auto property = properties.find (slot.property); property != properties.end ()) {
	    this->m_userTextureListeners.push_back (property->second->listen (
		[this] (const DynamicValue&, DynamicValue::UpdateSource) { this->m_userTexturesChanged = true; }
	    ));
	}
    }
}

CPass::~CPass () {
    for (auto& unlisten : this->m_userTextureListeners) {
	unlisten ();
    }
    for (const auto& video : this->m_videoTextures) {
	video->decrementUsageCount ();
    }
    glDeleteVertexArrays (1, &m_vao);
    this->m_vao = GL_NONE;

    // destroy shader programs
    if (!glIsProgram (this->m_programID)) {
	return; // program already invalid or deleted
    }

    GLint shaderCount = 0;
    glGetProgramiv (this->m_programID, GL_ATTACHED_SHADERS, &shaderCount);

    if (shaderCount > 0) {
	std::vector<GLuint> attachedShaders (shaderCount);
	glGetAttachedShaders (this->m_programID, shaderCount, nullptr, attachedShaders.data ());

	for (GLuint s : attachedShaders) {
	    if (glIsShader (s)) {
		glDeleteShader (s);
	    }
	}
    }

    glDeleteProgram (this->m_programID);
    this->m_programID = 0;
}

std::shared_ptr<const TextureProvider> CPass::resolveTexture (
    std::shared_ptr<const TextureProvider> expected, int index, std::shared_ptr<const TextureProvider> previous
) {
    if (expected == nullptr) {
	if (const auto it = this->m_fbos.find (index); it != this->m_fbos.end ()) {
	    expected = it->second;
	}
    }

    // first check in the binds and replace it if necessary
    const auto it = this->m_binds.find (index);

    if (it == this->m_binds.end ()) {
	return expected;
    }

    // a bind named "previous" is just another way of telling it to use whatever texture there was already
    if (it->second == "previous") {
	return this->m_previousInput ?: (previous ?: expected);
    }

    // the bind actually has a name, search the FBO in the effect and return it
    return this->resolveFBO (it->second);
}

std::optional<std::string> CPass::userTextureName (const std::string& name) const {
    // a non-system user texture names a project property of type scenetexture: its value (a file the user picked,
    // or the author's default) is the texture; none picked keeps the slot's fallback (it was resolved as a texture
    // path named after the property, which failed and logged)
    const auto& properties = this->m_renderable.getScene ().getScene ().project.properties;
    const auto property = properties.find (name);

    if (property == properties.end ()) {
	return name;
    }

    if (const auto sceneTexture = property->second->asOrNull<Data::Model::PropertySceneTexture> ()) {
	const std::string& value = sceneTexture->getString ();

	if (value.empty ()) {
	    return std::nullopt;
	}

	return value;
    }

    // a usertexture naming another kind of property: in the library, `usershortcut` (3516106265's app dock), whose
    // texture is the picked shortcut's icon (WE names it "usershortcut_" + the property, GH 0x140184980). None picked
    // keeps the slot's texture (inferred: the author's default icon is the material's texture there); a Windows
    // shortcut's icon can't be read here, so a picked one keeps it too
    if (const auto text = property->second->asOrNull<Data::Model::PropertyTextInput> ()) {
	if (!text->getString ().empty ()) {
	    sLog.out ("CPass: usertexture ", name, " (", text->getString (), ") is a shortcut's icon: the slot keeps its texture");
	}
	return std::nullopt;
    }

    return name;
}

void CPass::addUserTexture (int index, const std::string& userTexture, const char* what) {
    const auto it = this->m_textures.find (index);
    UserTextureSlot slot {
	.index = index,
	.property = userTexture,
	.name = this->userTextureName (userTexture).value_or (""),
	.entry = nullptr,
	.below = it != this->m_textures.end () ? it->second : nullptr,
    };
    if (!slot.name.empty ()) {
	try {
	    auto texture = slot.name.find ("_rt_") == 0 || slot.name.find ("_alias_") == 0
		? this->resolveFBO (slot.name)
		: this->getContext ().resolveTexture (slot.name);

	    slot.entry = std::make_shared<TextureChainEntry> (TextureChainEntry {
		.texture = texture,
		.next = slot.below,
	    });

	    this->m_textures[index] = slot.entry;
	} catch (std::runtime_error& ex) {
	    sLog.error ("Cannot resolve user texture ", slot.name, " for ", what, " ", ex.what ());
	    WPENGINE_HEALTH ("missing_asset", { { "kind", "usertexture" }, { "path", slot.name }, { "message", WallpaperEngine::Health::brief (ex.what ()) } });
	}
    }

    const auto& properties = this->m_renderable.getScene ().getScene ().project.properties;
    if (const auto property = properties.find (userTexture);
	property != properties.end () && property->second->is<Data::Model::PropertySceneTexture> ()) {
	this->m_userTextureSlots.push_back (std::move (slot));
    }
}

void CPass::trackVideoTextures () {
    // a video in a slot plays while the pass lives: the scene plays only each image's own texture, so a video anywhere
    // else would never show a frame. One the pass holds already keeps playing (a count that touched 0 would stop it)
    std::vector<std::shared_ptr<const TextureProvider>> videos;
    for (const auto& chain : this->m_textures | std::views::values) {
	for (auto entry = chain; entry != nullptr; entry = entry->next) {
	    const auto& candidate = entry->texture;
	    if (candidate == nullptr || candidate->getVideoPlayer () == nullptr
		|| candidate == this->m_renderable.getTexture () || std::ranges::find (videos, candidate) != videos.end ()) {
		continue;
	    }
	    videos.push_back (candidate);
	}
    }
    for (const auto& video : videos) {
	if (std::ranges::find (this->m_videoTextures, video) == this->m_videoTextures.end ()) {
	    video->incrementUsageCount ();
	}
    }
    for (const auto& video : this->m_videoTextures) {
	if (std::ranges::find (videos, video) == videos.end ()) {
	    video->decrementUsageCount ();
	}
    }
    this->m_videoTextures = std::move (videos);
}

void CPass::rebindUserTextures () {
    std::vector<int> changed;
    std::vector<std::string> dropped;
    for (auto& slot : this->m_userTextureSlots) {
	const std::string name = this->userTextureName (slot.property).value_or ("");
	if (name == slot.name) {
	    continue;
	}
	std::shared_ptr<const TextureProvider> texture = nullptr;
	if (!name.empty ()) {
	    try {
		texture = name.find ("_rt_") == 0 || name.find ("_alias_") == 0 ? this->resolveFBO (name)
										 : this->getContext ().resolveTexture (name);
	    } catch (std::runtime_error& ex) {
		// a pick that doesn't load: the unit's own texture shows, as at the build
		sLog.error ("Cannot resolve user texture ", name, " picked for ", slot.property, " ", ex.what ());
		WPENGINE_HEALTH ("missing_asset", { { "kind", "usertexture" }, { "path", name }, { "message", WallpaperEngine::Health::brief (ex.what ()) } });
	    }
	}
	dropped.push_back (slot.name);
	slot.name = name;
	const auto replacement = texture == nullptr
	    ? nullptr
	    : std::make_shared<TextureChainEntry> (TextureChainEntry { .texture = texture, .next = slot.below });
	if (replacement == nullptr && slot.entry == nullptr) {
	    continue;
	}
	// the link that points at the slot's entry (none: at what was under it): the unit's head, or the next of an
	// entry an effect override or a bind put on top of it
	const auto old = slot.entry != nullptr ? slot.entry : slot.below;
	std::shared_ptr<TextureChainEntry>* link = &this->m_textures[slot.index];
	while (*link != nullptr && *link != old) {
	    link = &(*link)->next;
	}
	if (*link != old) {
	    continue;
	}
	*link = replacement != nullptr ? replacement : slot.below;
	// another slot on the same unit that sat on this one now sits on what took its place
	for (auto& other : this->m_userTextureSlots) {
	    if (&other != &slot && other.index == slot.index && slot.entry != nullptr && other.below == slot.entry) {
		other.below = *link;
	    }
	}
	slot.entry = replacement;
	if (this->m_textures[slot.index] == nullptr) {
	    this->m_textures.erase (slot.index);
	}
	changed.push_back (slot.index);
    }

    // WE defines a `formatcombo` slot's TEX<n>FORMAT (and a `components` slot's combos) from the texture bound there: a
    // texture of another format (an RGBA picture where a single-channel mask was) needs the program compiled with it.
    // One of the same format keeps the program
    if (std::ranges::any_of (changed, [this] (int index) {
	    const auto compiled = this->m_compiledFormats.find (index);
	    if (compiled == this->m_compiledFormats.end ()) {
		return false;
	    }
	    const auto now = this->shaderFormatOf (index, compiled->second.defaultName);
	    return now.format != compiled->second.texture.format || now.flags != compiled->second.texture.flags;
	})) {
	this->rebuildProgram ();
    }

    for (const int index : changed) {
	const std::string resolution = "g_Texture" + std::to_string (index) + "Resolution";
	const auto it = this->m_textures.find (index);
	const auto texture = it == this->m_textures.end ()
	    ? nullptr
	    : this->resolveTexture (it->second->texture, index, this->m_renderable.getTexture ());
	if (index == 0) {
	    continue; // g_Texture0Resolution follows the texture bound each render (setupRenderTexture)
	}
	const glm::vec4* size = texture != nullptr ? texture->getResolution () : nullptr;
	if (size == nullptr) {
	    // nothing bound: the uniform must not point into a texture that's gone
	    this->addUniform (resolution, glm::vec4 (0.0f));
	    continue;
	}
	this->addUniform (resolution, size);
	if (size->x > 0.0f && size->y > 0.0f) {
	    auto& texel = this->m_textureTexels[index];
	    texel = glm::vec4 (1.0f / size->x, 1.0f / size->y, size->x, size->y);
	    this->addUniform ("g_Texture" + std::to_string (index) + "Texel", &texel);
	}
    }
    this->trackVideoTextures ();
    // the replaced picks no pass holds any more go: their pixels, or their decoders
    for (const auto& name : dropped) {
	this->getContext ().forgetFileTexture (name);
    }
}

std::shared_ptr<const CFBO> CPass::resolveFBO (const std::string& name) const {
    auto fbo = this->m_fboProvider->find (name);

    if (fbo == nullptr) {
	sLog.exception ("Tried to resolve and FBO without any luck: ", name);
    }

    return fbo;
}

void CPass::setupRenderFramebuffer () const {
    // set the framebuffer we're drawing to
    glBindFramebuffer (GL_FRAMEBUFFER, this->m_drawTo->getFramebuffer ());

    // set proper viewport based on what we're drawing to
    glViewport (0, 0, this->m_drawTo->getRealWidth (), this->m_drawTo->getRealHeight ());

    // set texture blending
    switch (this->getBlendingMode ()) {
	case BlendingMode_Translucent:
	    glEnable (GL_BLEND);
	    glBlendFuncSeparate (GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	    break;
	case BlendingMode_Additive:
	    glEnable (GL_BLEND);
	    glBlendFuncSeparate (GL_SRC_ALPHA, GL_ONE, GL_SRC_ALPHA, GL_ONE);
	    break;
	case BlendingMode_Normal:
	    glEnable (GL_BLEND);
	    glBlendFuncSeparate (GL_ONE, GL_ZERO, GL_ONE, GL_ZERO);
	    break;
	case BlendingMode_AlphaToCoverage:
	    // WE: no blending, AlphaToCoverageEnable (its blend states, GH 0x14009ac30), into an MSAA target (the
	    // owner's x8): a pixel keeps its alpha's share of the samples. Our targets have one sample, so that share
	    // is an alpha blend. A shader with the ALPHATOCOVERAGE combo has already sharpened (or, on GLSL, cut) the
	    // alpha; an effect's last pass that took the layer's blending hasn't, so its transparent pixels stay
	    // transparent (3354740764's dog: before, drawn unblended, the layer's box was opaque black)
	    glEnable (GL_BLEND);
	    glBlendFuncSeparate (GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	    break;
	default:
	    glDisable (GL_BLEND);
	    break;
    }

    switch (this->getDepthtest ()) {
	case DepthtestMode_Enabled:
	    glEnable (GL_DEPTH_TEST);
	    glDepthFunc (GL_LEQUAL);
	    break;
	case DepthtestMode_Disabled:
	default:
	    glDisable (GL_DEPTH_TEST);
	    break;
    }

    switch (this->m_pass.cullmode) {
	case CullingMode_Normal:
	    glEnable (GL_CULL_FACE);
	    break;

	case CullingMode_Disable:
	default:
	    glDisable (GL_CULL_FACE);
	    break;
    }

    switch (this->getDepthwrite ()) {
	case DepthwriteMode_Enabled:
	    glDepthMask (true);
	    break;

	case DepthwriteMode_Disabled:
	default:
	    glDepthMask (false);
	    break;
    }
}

void CPass::setupRenderTexture () {
    // use the shader we have registered
    glUseProgram (this->m_programID);

    auto texture0 = this->resolveTexture0 ();
    const auto animation = this->resolveTextureAnimationState (texture0);

    this->bindTextureUnit (0, texture0, animation.currentTexture);
    this->bindTextureOverrides (animation.currentTexture, texture0);

    if (texture0 != nullptr) {
	this->m_texture0Resolution = *texture0->getResolution ();
    }

    // used in animations when one of the frames is vertical instead of horizontal
    // rotation with translation = origin and end of the image to display
    if (this->g_Texture0Rotation != -1) {
	glUniform4f (
	    this->g_Texture0Rotation, animation.rotation.x, animation.rotation.y, animation.rotation.z,
	    animation.rotation.w
	);
    }
    // this actually picks the origin point of the image from the atlast
    if (this->g_Texture0Translation != -1) {
	glUniform2f (this->g_Texture0Translation, animation.translation.x, animation.translation.y);
    }
}

std::shared_ptr<const TextureProvider> CPass::resolveTexture0 () {
    auto texture0 = this->resolveTexture (this->m_input, 0, this->m_input);
    const auto it = this->m_textures.find (0);

    if (it == this->m_textures.end () || (this->m_inputIsTexture0 && texture0 != nullptr)) {
	return texture0;
    }

    auto& chain = it->second;

    do {
	texture0 = chain->texture;

	if (texture0 == nullptr) {
	    if (this->m_previousInput != nullptr && this->m_previousInput->isReady ()) {
		return this->m_previousInput;
	    }

	    if (this->m_input != nullptr && this->m_input->isReady ()) {
		return this->m_input;
	    }
	} else if (texture0->isReady ()) {
	    return texture0;
	}

	chain = chain->next;
    } while (chain != nullptr);

    // got to the end of the chain, use previous input or current input if available
    if (this->m_previousInput != nullptr && this->m_previousInput->isReady ()) {
	return this->m_previousInput;
    }

    // last resort, doesn't matter if the input is ready or not
    return this->m_input;
}

CPass::TextureAnimationState
CPass::resolveTextureAnimationState (const std::shared_ptr<const TextureProvider>& texture) const {
    TextureAnimationState state;

    if (texture == nullptr || !texture->isAnimated ()) {
	return state;
    }

    double currentRenderTime = fmod (
	this->m_renderable.getTextureAnimationTime (), this->m_renderable.getAnimationTime ()
    );

    for (const auto& frameCur : texture->getFrames ()) {
	currentRenderTime -= frameCur->frametime;

	if (currentRenderTime > 0.0f) {
	    continue;
	}

	state.currentTexture = frameCur->frameNumber;
	state.translation.x = frameCur->x / texture->getTextureWidth (state.currentTexture);
	state.translation.y = frameCur->y / texture->getTextureHeight (state.currentTexture);

	state.rotation.x = frameCur->width1 / static_cast<float> (texture->getTextureWidth (state.currentTexture));
	state.rotation.y = frameCur->width2 / static_cast<float> (texture->getTextureWidth (state.currentTexture));
	state.rotation.z = frameCur->height2 / static_cast<float> (texture->getTextureHeight (state.currentTexture));
	state.rotation.w = frameCur->height1 / static_cast<float> (texture->getTextureHeight (state.currentTexture));
	break;
    }

    return state;
}

bool CPass::samplerIsUsed (int index) const {
    const auto it = this->m_samplerUsed.find (index);
    if (it != this->m_samplerUsed.end ()) {
	return it->second;
    }

    const std::string name = "g_Texture" + std::to_string (index);
    const bool used = glGetUniformLocation (this->m_programID, name.c_str ()) != -1;
    this->m_samplerUsed.emplace (index, used);
    return used;
}

void CPass::bindTextureUnit (int index, const std::shared_ptr<const TextureProvider>& texture, uint32_t frame) const {
    if (texture == nullptr) {
	return;
    }

    GLuint id = texture->getTextureID (frame);

    // a unit sampling the FBO this pass draws into (a blend mode's g_Texture4, a compose layer's _rt_FullFrameBuffer
    // on its last pass) reads a copy taken before the draw, as WE copies the framebuffer before such a pass: sampling
    // the bound target is a GL feedback loop, undefined (noise or stale texels)
    // (only a sampler the program uses: genericimage4/genericparticle declare g_Texture3 = _rt_MipMappedFrameBuffer
    // for REFLECTION/REFRACT, compiled out otherwise; WE copies only for a material that reads it)
    if (this->m_drawTo != nullptr && id != GL_NONE && id == this->m_drawTo->getTextureID (0)
	&& this->samplerIsUsed (index)) {
	if (this->m_drawToCopy == nullptr) {
	    this->m_drawToCopy = this->m_renderable.getScene ().copyForSampling (*this->m_drawTo);
	    glBindFramebuffer (GL_FRAMEBUFFER, this->m_drawTo->getFramebuffer ());
	}

	id = this->m_drawToCopy->getTextureID (0);
    }

    glActiveTexture (GL_TEXTURE0 + index);
    glBindTexture (GL_TEXTURE_2D, id);
}

void CPass::bindTextureOverrides (uint32_t currentTexture, std::shared_ptr<const TextureProvider>& texture0) const {
    for (auto [index, chain] : this->m_textures) {
	if (index == 0 && this->m_inputIsTexture0 && texture0 != nullptr) {
	    continue;
	}
	// find the expected texture
	auto expectedTexture = chain->texture;

	do {
	    if (expectedTexture == nullptr) {
		if (this->m_previousInput != nullptr && this->m_previousInput->isReady ()) {
		    expectedTexture = this->m_previousInput;
		    break;
		}

		if (this->m_input != nullptr && this->m_input->isReady ()) {
		    expectedTexture = this->m_input;
		    break;
		}
	    } else if (expectedTexture->isReady ()) {
		break;
	    }

	    chain = chain->next;
	    expectedTexture = chain == nullptr ? nullptr : chain->texture;
	} while (chain != nullptr);

	if (expectedTexture == nullptr && this->m_previousInput != nullptr && this->m_previousInput->isReady ()) {
	    expectedTexture = this->m_previousInput;
	}

	if (expectedTexture == nullptr) {
	    expectedTexture = this->m_input;
	}

	this->bindTextureUnit (index, expectedTexture, index == 0 ? currentTexture : 0);

	if (index == 0) {
	    texture0 = expectedTexture;
	}
    }
}

void CPass::setupRenderReferenceUniforms () {
    // add reference uniforms
    for (const auto& value : this->m_referenceUniforms | std::views::values) {
	switch (value->type) {
	    case Double:
		glUniform1d (value->id, *static_cast<const double*> (*value->value));
		break;
	    case Float:
		glUniform1f (value->id, *static_cast<const float*> (*value->value));
		break;
	    case Integer:
		glUniform1i (value->id, *static_cast<const int*> (*value->value));
		break;
	    case Vector4:
		glUniform4fv (value->id, 1, glm::value_ptr (*static_cast<const glm::vec4*> (*value->value)));
		break;
	    case Vector3:
		glUniform3fv (value->id, 1, glm::value_ptr (*static_cast<const glm::vec3*> (*value->value)));
		break;
	    case Vector2:
		glUniform2fv (value->id, 1, glm::value_ptr (*static_cast<const glm::vec2*> (*value->value)));
		break;
	    case Matrix4:
		glUniformMatrix4fv (
		    value->id, 1, GL_FALSE, glm::value_ptr (*static_cast<const glm::mat4*> (*value->value))
		);
		break;
	    case Matrix3:
		glUniformMatrix3fv (
		    value->id, 1, GL_FALSE, glm::value_ptr (*static_cast<const glm::mat3*> (*value->value))
		);
		break;
	}
    }
}

void CPass::setupRenderUniforms () {
    // add uniforms
    for (const auto& value : this->m_uniforms | std::views::values) {
	switch (value->type) {
	    case Double:
		glUniform1dv (value->id, value->count, static_cast<const double*> (value->value));
		break;
	    case Float:
		glUniform1fv (value->id, value->count, static_cast<const float*> (value->value));
		break;
	    case Integer:
		glUniform1iv (value->id, value->count, static_cast<const int*> (value->value));
		break;
	    // TODO: THESE MIGHT NEED SPECIAL TREATMENT? IDK ONLY SUPPORT 1 FOR NOW
	    case Vector4:
		glUniform4fv (value->id, 1, glm::value_ptr (*static_cast<const glm::vec4*> (value->value)));
		break;
	    case Vector3:
		glUniform3fv (value->id, 1, glm::value_ptr (*static_cast<const glm::vec3*> (value->value)));
		break;
	    case Vector2:
		glUniform2fv (value->id, 1, glm::value_ptr (*static_cast<const glm::vec2*> (value->value)));
		break;
	    case Matrix4:
		glUniformMatrix4fv (
		    value->id, 1, GL_FALSE, glm::value_ptr (*static_cast<const glm::mat4*> (value->value))
		);
		break;
	    case Matrix3:
		glUniformMatrix3fv (
		    value->id, 1, GL_FALSE, glm::value_ptr (*static_cast<const glm::mat3*> (value->value))
		);
		break;
	}
    }
}

void CPass::setupRenderAttributes () const {
    if (this->m_setupAttribsCallback) {
	this->m_setupAttribsCallback ();
	return;
    }

    for (const auto& cur : this->m_attribs) {
	glEnableVertexAttribArray (cur->id);
	glBindBuffer (GL_ARRAY_BUFFER, *cur->value);
	glVertexAttribPointer (cur->id, cur->elements, cur->type, GL_FALSE, 0, nullptr);

#if !NDEBUG
	glObjectLabel (
	    GL_BUFFER, *cur->value, -1,
	    ("Image " + std::to_string (this->m_renderable.getId ()) + " Pass " + this->m_pass.shader + " " + cur->name)
		.c_str ()
	);
#endif /* DEBUG */
    }
}

void CPass::renderGeometry () const {
    if (this->m_drawGeometryCallback) {
	this->m_drawGeometryCallback ();
	return;
    }

    // start actual rendering now
    glBindBuffer (GL_ARRAY_BUFFER, this->a_Position);
    glDrawArrays (GL_TRIANGLES, 0, 6);
}

void CPass::cleanupRenderSetup () {
    if (this->m_cleanupAttribsCallback) {
	this->m_cleanupAttribsCallback ();
    } else {
	// disable vertex attribs array
	for (const auto& cur : this->m_attribs) {
	    glDisableVertexAttribArray (cur->id);
	}
    }

    // unbind all the used textures
    glActiveTexture (GL_TEXTURE0);
    glBindTexture (GL_TEXTURE_2D, 0);

    // continue on the map from the second texture
    for (const auto& index : this->m_textures | std::views::keys) {
	glActiveTexture (GL_TEXTURE0 + index);
	glBindTexture (GL_TEXTURE_2D, 0);
    }
}

void CPass::setSwap (std::string first, std::string second) {
    this->m_swap = std::make_pair (std::move (first), std::move (second));
}

bool CPass::isSwap () const { return this->m_swap.has_value (); }

void CPass::render () {
    if (this->m_swap.has_value ()) {
	// `command: swap`: the stock fluid simulation ping-pongs its velocity and dye FBOs at the end of the chain, so
	// the next frame reads (as the first name) what this one drew into the second. Inferred from that use: WE parses
	// the command (2) but its runtime wasn't traced
	const auto first = this->m_fboProvider->find (this->m_swap->first);
	const auto second = this->m_fboProvider->find (this->m_swap->second);
	if (first != nullptr && second != nullptr && first != second) {
	    first->swapContents (*second);
	}
	return;
    }

    if (this->m_userTexturesChanged.exchange (false)) {
	this->rebindUserTextures ();
    }

    // the videos in its slots show the frame due now (the scene does this for each image's own texture)
    for (const auto& video : this->m_videoTextures) {
	video->update ();
    }

    // set the VAO for now
    glBindVertexArray (this->m_vao);

    const auto& debug = this->getContext ().getContext ().config;
    if (debug.passLog) {
	sLog.out (
	    "Render pass object=", this->m_renderable.getId (), " shader=", this->m_pass.shader,
	    " target=", this->m_target.has_value () ? this->m_target.value ().get () : std::string ("<screen/local>"),
	    " drawTo=", this->m_drawTo ? this->m_drawTo->getName () : std::string ("<null>"),
	    " drawSize=", textureSizeLabel (this->m_drawTo), " inputSize=", textureSizeLabel (this->m_input)
	);
	for (const auto* uniformName : { "g_TintColor", "g_CompositeColor", "g_BlendAlpha", "g_CompositeAlpha" }) {
	    const auto uniform = this->m_uniforms.find (uniformName);
	    if (uniform == this->m_uniforms.end ()) {
		continue;
	    }

	    switch (uniform->second->type) {
		case Vector3:
		    {
			const auto* v = static_cast<const glm::vec3*> (uniform->second->value);
			sLog.out ("  uniform ", uniformName, "=", v->x, " ", v->y, " ", v->z);
			break;
		    }
		case Float:
		    {
			const auto* v = static_cast<const float*> (uniform->second->value);
			sLog.out ("  uniform ", uniformName, "=", *v);
			break;
		    }
		default:
		    break;
	    }
	}
    }

    if (this->m_drawTo == nullptr) {
	sLog.error ("Skipping render pass for object ", this->m_renderable.getId (), ": no destination FBO set");
	WPENGINE_HEALTH ("pass_error", { { "object", this->m_renderable.getId () }, { "shader", this->m_pass.shader }, { "message", "render pass skipped: no destination FBO set" } });
	return;
    }

    if (this->m_input == nullptr) {
	sLog.error ("Skipping render pass for object ", this->m_renderable.getId (), ": no input texture set");
	WPENGINE_HEALTH ("pass_error", { { "object", this->m_renderable.getId () }, { "shader", this->m_pass.shader }, { "message", "render pass skipped: no input texture set" } });
	return;
    }

    this->setupRenderFramebuffer ();
    // `alphawriting` enabled / disabled: the pass writes alpha, or doesn't, whatever the layer decided (its last
    // pass keeps the target's alpha, CImage::render); default leaves that. The mask is put back after the draw.
    // Inferred: WE's names (GH 0x140186aa0), the colour-write-mask effect read from the names
    GLboolean mask[4] = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    const bool alphaOverride = this->m_pass.alphawriting != AlphawritingMode_Default;
    if (alphaOverride) {
	glGetBooleanv (GL_COLOR_WRITEMASK, mask);
	glColorMask (mask[0], mask[1], mask[2], this->m_pass.alphawriting == AlphawritingMode_Enabled);
    }
    this->m_drawToCopy = nullptr;
    this->setupRenderTexture ();
    this->setupRenderUniforms ();
    this->setupRenderReferenceUniforms ();
    this->setupRenderAttributes ();
    this->renderGeometry ();
    this->cleanupRenderSetup ();
    if (alphaOverride) {
	glColorMask (mask[0], mask[1], mask[2], mask[3]);
    }
}

std::shared_ptr<const FBOProvider> CPass::getFBOProvider () const { return this->m_fboProvider; }

void CPass::setTexture (int index, std::shared_ptr<const TextureProvider> texture) {
    this->m_textures[index] = std::make_shared<TextureChainEntry> (TextureChainEntry {
	.texture = std::move (texture),
	.next = nullptr,
    });
}

const CRenderable& CPass::getRenderable () const { return this->m_renderable; }

void CPass::setDestination (std::shared_ptr<const CFBO> drawTo) { this->m_drawTo = std::move (drawTo); }

const std::shared_ptr<const CFBO>& CPass::getDestination () const { return this->m_drawTo; }

void CPass::setInput (std::shared_ptr<const TextureProvider> input) { this->m_input = std::move (input); }

void CPass::setInputIsTexture0 (bool inputIsTexture0) { this->m_inputIsTexture0 = inputIsTexture0; }


void CPass::setPreviousInput (std::shared_ptr<const TextureProvider> input) {
    this->m_previousInput = std::move (input);
}

void CPass::setModelViewProjectionMatrix (const glm::mat4* projection) {
    this->m_modelViewProjectionMatrix = projection;
}

void CPass::setModelViewProjectionMatrixInverse (const glm::mat4* projection) {
    this->m_modelViewProjectionMatrixInverse = projection;
}

void CPass::setModelMatrix (const glm::mat4* model) { this->m_modelMatrix = model; }

void CPass::setLayerModelMatrix (const glm::mat4* layerModel) { this->m_layerModelMatrix = layerModel; }

void CPass::setEffectTextureProjection (const glm::mat4* projection, const glm::mat4* inverse) {
    this->m_effectTextureProjection = projection;
    this->m_effectTextureProjectionInverse = inverse;
}

void CPass::setViewProjectionMatrix (const glm::mat4* viewProjection) { this->m_viewProjectionMatrix = viewProjection; }

void CPass::setBlendingMode (BlendingMode blendingmode) { this->m_blendingmode = blendingmode; }

BlendingMode CPass::getBlendingMode () const { return this->m_blendingmode; }

void CPass::setDepthModes (std::optional<DepthtestMode> depthtest, std::optional<DepthwriteMode> depthwrite) {
    this->m_depthtestOverride = depthtest;
    this->m_depthwriteOverride = depthwrite;
}

DepthtestMode CPass::getDepthtest () const { return this->m_depthtestOverride.value_or (this->m_pass.depthtest); }

DepthwriteMode CPass::getDepthwrite () const { return this->m_depthwriteOverride.value_or (this->m_pass.depthwrite); }

void CPass::setTexCoord (GLuint texcoord) { this->a_TexCoord = texcoord; }

void CPass::setPosition (GLuint position) { this->a_Position = position; }

const MaterialPass& CPass::getPass () const { return this->m_pass; }

std::optional<std::reference_wrapper<std::string>> CPass::getTarget () const { return this->m_target; }

Render::Shaders::Shader* CPass::getShader () const { return this->m_shader; }

GLuint CPass::getProgramID () const { return this->m_programID; }

void CPass::setGeometryCallback (
    GeometryCallback setupAttribs, GeometryCallback drawGeometry, GeometryCallback cleanupAttribs
) {
    this->m_setupAttribsCallback = std::move (setupAttribs);
    this->m_drawGeometryCallback = std::move (drawGeometry);
    this->m_cleanupAttribsCallback = std::move (cleanupAttribs);
}

GLuint CPass::compileShader (const char* shader, GLuint type) {
    // reserve shaders in OpenGL
    const GLuint shaderID = glCreateShader (type);

    glShaderSource (shaderID, 1, &shader, nullptr);
    glCompileShader (shaderID);

    GLint result = GL_FALSE;
    int infoLogLength = 0;

    // ensure the vertex shader was correctly compiled
    glGetShaderiv (shaderID, GL_COMPILE_STATUS, &result);
    glGetShaderiv (shaderID, GL_INFO_LOG_LENGTH, &infoLogLength);

    if (infoLogLength > 0) {
	const auto logBuffer = new char[infoLogLength + 1];
	// ensure logBuffer ends with a \0
	memset (logBuffer, 0, infoLogLength + 1);
	// get information about the error
	glGetShaderInfoLog (shaderID, infoLogLength, nullptr, logBuffer);
	// throw an exception about the issue
	std::stringstream buffer;
	buffer << logBuffer << std::endl << "Compiled source code:" << std::endl << shader;
	// free the buffer
	delete[] logBuffer;

	if (result == GL_FALSE) {
	    WPENGINE_HEALTH (
		"shader_error", { { "stage", "gl" }, { "unit", type == GL_VERTEX_SHADER ? "vertex" : "fragment" },
				  { "message", WallpaperEngine::Health::brief (buffer.str ()) } }
	    );
	    // shader compilation failed completely, throw an exception
	    sLog.exception (buffer.str ());
	} else {
	    // some warning was emitted, log the error and keep chuging along
	    sLog.error (buffer.str ());
	}
    }

    return shaderID;
}

Render::Shaders::ResolvedTexture CPass::shaderFormatOf (int index, const std::string& defaultName) const {
    // what setupTextureUniforms will bind at `index`, most important first: a bind, the effect's user / plain texture
    // overrides, the pass's user / plain textures, the sampler's default
    std::string name;
    const auto pick = [&] (const TextureMap& map, bool user) {
	if (!name.empty ()) {
	    return;
	}
	const auto it = map.find (index);
	if (it == map.end ()) {
	    return;
	}
	if (user) {
	    name = this->userTextureName (it->second).value_or ("");
	} else {
	    name = it->second;
	}
    };
    if (const auto bind = this->m_binds.find (index); bind != this->m_binds.end ()) {
	if (bind->second == "previous") {
	    return {}; // the chain's previous output: an RGBA target
	}
	name = bind->second;
    }
    pick (this->m_override.usertextures, true);
    pick (this->m_override.textures, false);
    pick (this->m_pass.usertextures, true);
    pick (this->m_pass.textures, false);
    if (name.empty ()) {
	name = defaultName;
    }
    if (name.empty ()) {
	return {};
    }
    std::shared_ptr<const TextureProvider> texture = nullptr;
    try {
	if (name.find ("_rt_") == 0 || name.find ("_alias_") == 0) {
	    texture = this->m_fboProvider->find (name);
	} else {
	    texture = this->getContext ().resolveTexture (name);
	}
    } catch (const std::exception&) {
	return {}; // reported when it's bound
    }
    if (texture == nullptr) {
	return {};
    }
    const uint32_t flags = texture->getFlags ();
    // a .tex holding a JPEG / PNG is decoded to RGBA8 (CTexture::setupInternalFormat)
    if (const auto* tex = dynamic_cast<const CTexture*> (texture.get ());
	tex != nullptr && tex->isFreeImage ()) {
	return { 0, flags };
    }
    const auto format = texture->getFormat ();
    return { format == TextureFormat_UNKNOWN ? 0 : static_cast<int> (format), flags };
}

void CPass::setupShaders () {
    // ensure the constants are defined
    const auto texture0 = this->m_renderable.getTexture ();

    // copy the combos from the pass
    this->m_combos.insert (this->m_pass.combos.begin (), this->m_pass.combos.end ());

    // TODO: THE VALUES ARE THE SAME AS THE ENUMERATION, SO MAYBE IT HAS TO BE SPECIFIED FOR THE TEXTURE 0 OF ALL
    // ELEMENTS?
    if (texture0 != nullptr) {
	if (texture0->getFormat () == TextureFormat_RG88) {
	    this->m_combos.insert_or_assign ("TEX0FORMAT", 8);
	} else if (texture0->getFormat () == TextureFormat_R8) {
	    this->m_combos.insert_or_assign ("TEX0FORMAT", 9);
	}
    }

    const auto formats = std::make_shared<std::map<int, CompiledFormat>> ();
    {
	const Timing::Scope timing (Timing::Phase::ShaderText);
	this->m_shader = this->buildShader (formats);
    }
    this->m_programID = this->linkProgram (*this->m_shader);
    this->m_compiledFormats = std::move (*formats);

    // first setup the default values, these will be overwritten by future values
    this->setupShaderVariables ();
    // setup uniforms
    this->setupUniforms ();
    // setup attributes too
    this->setupAttributes ();
    // get information from the program, like uniforms, etc
    // support three textures for now
    this->g_Texture0Rotation = glGetUniformLocation (this->m_programID, "g_Texture0Rotation");
    this->g_Texture0Translation = glGetUniformLocation (this->m_programID, "g_Texture0Translation");
}

Render::Shaders::Shader* CPass::buildShader (const std::shared_ptr<std::map<int, CompiledFormat>>& formats) {
    // TODO: REVIEW THE SHADER TEXTURES HERE, THE ONES PASSED ON TO THE SHADER SHOULD NOT BE IN THE LIST
    // TODO: USED TO BUILD THE TEXTURES LATER
    // use the combos copied from the pass so it includes the texture format
    const std::string& shaderName
	= this->m_override.shaderOverride.has_value () ? this->m_override.shaderOverride.value () : this->m_pass.shader;

    TextureMap passTextures = this->m_pass.textures;
    for (const auto& [index, texture] : this->m_pass.usertextures) {
	passTextures.insert_or_assign (index, texture);
    }

    // the units keep the resolver: the record it writes is shared, never a reference into this frame
    auto* shader = new Render::Shaders::Shader (
	this->m_renderable.getAssetLocator (), shaderName, this->m_combos, this->m_override.combos, passTextures,
	this->m_override.textures, this->m_override.constants,
	[this, formats] (int index, const std::string& defaultName) {
	    const auto resolved = this->shaderFormatOf (index, defaultName);
	    formats->insert_or_assign (index, CompiledFormat { .defaultName = defaultName, .texture = resolved });
	    return resolved;
	}
    );

    shader->setCacheDir (this->getContext ().getContext ().config.shaderCacheDir);
    return shader;
}

GLuint CPass::linkProgram (Render::Shaders::Shader& shader, GLuint attribsOf) const {
    const std::string& shaderName
	= this->m_override.shaderOverride.has_value () ? this->m_override.shaderOverride.value () : this->m_pass.shader;
    // WPENGINE_HEALTH: a compile error names the shader
    const WallpaperEngine::Health::Scope healthShader ("shader", shaderName);
    const std::string* vertexText = nullptr;
    const std::string* fragmentText = nullptr;
    {
	const Timing::Scope timing (Timing::Phase::ShaderText);
	vertexText = &shader.vertex ();
	fragmentText = &shader.fragment ();
    }
    std::optional<Timing::Scope> glsl (std::in_place, Timing::Phase::Glsl);
    const auto [vertex, fragment] = Shaders::GLSLContext::get ().toGlsl (
	*vertexText, *fragmentText, this->getContext ().getContext ().config.shaderCacheDir
    );
    glsl.reset ();

    // the driver's part, to the link status (its read waits for the link)
    const Timing::ProgramScope timing (vertex, fragment);
    // compile the shaders
    const GLuint vertexShaderID = compileShader (vertex.c_str (), GL_VERTEX_SHADER);
    GLuint fragmentShaderID = 0;
    try {
	fragmentShaderID = compileShader (fragment.c_str (), GL_FRAGMENT_SHADER);
    } catch (...) {
	glDeleteShader (vertexShaderID);
	throw;
    }
    // create the final program
    const GLuint programID = glCreateProgram ();
    // link the shaders together
    glAttachShader (programID, vertexShaderID);
    glAttachShader (programID, fragmentShaderID);
    // a program built again keeps its attributes where they were: a geometry callback (particles) set its vertex
    // array up once against the first program's locations
    if (attribsOf != 0) {
	GLint count = 0;
	glGetProgramiv (attribsOf, GL_ACTIVE_ATTRIBUTES, &count);
	for (GLint i = 0; i < count; i++) {
	    GLchar name[256];
	    GLsizei length = 0;
	    GLint size = 0;
	    GLenum type = 0;
	    glGetActiveAttrib (attribsOf, static_cast<GLuint> (i), sizeof (name), &length, &size, &type, name);
	    if (const GLint location = glGetAttribLocation (attribsOf, name); location >= 0) {
		glBindAttribLocation (programID, static_cast<GLuint> (location), name);
	    }
	}
    }
    glLinkProgram (programID);
    // check that the shader was properly linked
    GLint result = GL_FALSE;
    int infoLogLength = 0;

    glGetProgramiv (programID, GL_LINK_STATUS, &result);
    glGetProgramiv (programID, GL_INFO_LOG_LENGTH, &infoLogLength);

    // after being liked shaders can be dettached and deleted
    const auto releaseShaders = [&] () {
	glDetachShader (programID, vertexShaderID);
	glDetachShader (programID, fragmentShaderID);
	glDeleteShader (vertexShaderID);
	glDeleteShader (fragmentShaderID);
    };

    if (infoLogLength > 0) {
	const auto logBuffer = new char[infoLogLength + 1];
	// ensure logBuffer ends with a \0
	memset (logBuffer, 0, infoLogLength + 1);
	// get information about the error
	glGetProgramInfoLog (programID, infoLogLength, nullptr, logBuffer);
	// throw an exception about the issue
	const std::string message = logBuffer;
	// free the buffer
	delete[] logBuffer;
	if (result == GL_FALSE) {
	    WPENGINE_HEALTH ("shader_error", { { "stage", "gl" }, { "unit", "link" }, { "message", WallpaperEngine::Health::brief (message) } });
	    releaseShaders ();
	    glDeleteProgram (programID);
	    // shader compilation failed completely, throw an exception
	    sLog.exception (message);
	} else {
	    // some warning was emitted, log the error and keep chuging along
	    sLog.error (message);
	}
    }

#if !NDEBUG
    glObjectLabel (GL_PROGRAM, programID, -1, shaderName.c_str ());
    glObjectLabel (GL_SHADER, vertexShaderID, -1, (shaderName + ".vert").c_str ());
    glObjectLabel (GL_SHADER, fragmentShaderID, -1, (shaderName + ".frag").c_str ());
#endif /* DEBUG */

    releaseShaders ();
    return programID;
}

void CPass::rebuildProgram () {
    // the shader built for the new formats only gives the program its text: the uniforms the build registered from
    // the first shader's parameters point into that one, and its parameters are the same (read from every #if branch)
    const auto formats = std::make_shared<std::map<int, CompiledFormat>> ();
    GLuint programID = 0;
    try {
	const std::unique_ptr<Render::Shaders::Shader> shader (this->buildShader (formats));
	programID = this->linkProgram (*shader, this->m_programID);
    } catch (const std::exception& ex) {
	// the slot reads the new texture in the old format, as before a rebuild existed
	sLog.error ("CPass: the program of ", this->m_pass.shader, " for a slot's new texture format failed: ", ex.what ());
	return;
    }

    const GLuint old = this->m_programID;
    this->m_programID = programID;
    this->m_compiledFormats = std::move (*formats);
    this->m_samplerUsed.clear ();
    for (auto* uniform : this->m_uniforms | std::views::values) {
	uniform->id = glGetUniformLocation (programID, uniform->name.c_str ());
    }
    for (auto* uniform : this->m_referenceUniforms | std::views::values) {
	uniform->id = glGetUniformLocation (programID, uniform->name.c_str ());
    }
    // a uniform only the new combo reads: a sampler, or a material parameter at its default (a registration made
    // where its location was -1 was dropped, as at the build)
    GLint count = 0;
    glGetProgramiv (programID, GL_ACTIVE_UNIFORMS, &count);
    for (GLint i = 0; i < count; i++) {
	GLchar name[256];
	GLsizei length = 0;
	GLint size = 0;
	GLenum type = 0;
	glGetActiveUniform (programID, static_cast<GLuint> (i), sizeof (name), &length, &size, &type, name);
	const std::string uniform (name, static_cast<size_t> (length));
	if (this->m_uniforms.contains (uniform) || this->m_referenceUniforms.contains (uniform)) {
	    continue;
	}
	if (uniform.size () == 10 && uniform.starts_with ("g_Texture") && std::isdigit (static_cast<unsigned char> (uniform[9]))) {
	    this->addUniform (uniform, uniform[9] - '0');
	    continue;
	}
	for (const auto* unit : { &this->m_shader->getVertex (), &this->m_shader->getFragment () }) {
	    const auto& parameters = unit->getParameters ();
	    if (const auto it = std::ranges::find_if (parameters, [&uniform] (const ShaderVariable* parameter) {
		    return parameter->getName () == uniform;
		});
		it != parameters.end ()) {
		this->addUniform (*it);
		break;
	    }
	}
    }
    this->g_Texture0Rotation = glGetUniformLocation (programID, "g_Texture0Rotation");
    this->g_Texture0Translation = glGetUniformLocation (programID, "g_Texture0Translation");
    glDeleteProgram (old);
}

void CPass::setupAttributes () {
    this->addAttribute ("a_TexCoord", GL_FLOAT, 2, &this->a_TexCoord);
    this->addAttribute ("a_Position", GL_FLOAT, 3, &this->a_Position);
}

void CPass::setupTextureUniforms () {
    // a sampler the program compiled out reads nothing, so a render target its default names that this scene never
    // makes is no missing asset: the metadata is read whatever the #if, and WE's stock genericparticle, billboard4 and
    // generic4 declare g_Texture2 / g_Texture8 = _rt_FullDepthBuffer under SOFTBLENDING, off unless a material sets it.
    // Guard: host_api_test compiled_out_samplers_are_not_missing
    const auto absentAndUnused = [this] (int index, const std::string& name) {
	return (name.find ("_rt_") == 0 || name.find ("_alias_") == 0) && !this->samplerIsUsed (index)
	    && this->m_fboProvider->find (name) == nullptr;
    };

    // first set default textures extracted from the shader
    // vertex shader doesn't seem to have texture info
    // but for now just set first vertex's textures
    // and then try with fragment's and override any existing
    for (const auto& [index, textureName] : this->m_shader->getVertex ().getTextures ()) {
	if (absentAndUnused (index, textureName)) {
	    continue;
	}
	try {
	    auto texture = textureName.find ("_rt_") == 0 || textureName.find ("_alias_") == 0
		? this->resolveFBO (textureName)
		: this->getContext ().resolveTexture (textureName);

	    // create chain entry
	    this->m_textures[index] = std::make_shared<TextureChainEntry> (TextureChainEntry {
		.texture = texture,
		.next = nullptr,
	    });
	} catch (std::runtime_error& ex) {
	    sLog.error ("Cannot resolve texture ", textureName, " for fragment shader ", ex.what ());
	    WPENGINE_HEALTH ("missing_asset", { { "kind", "texture" }, { "path", textureName }, { "message", WallpaperEngine::Health::brief (ex.what ()) } });
	}
    }

    for (const auto& [index, textureName] : this->m_shader->getFragment ().getTextures ()) {
	if (absentAndUnused (index, textureName)) {
	    continue;
	}
	try {
	    auto texture = textureName.find ("_rt_") == 0 || textureName.find ("_alias_") == 0
		? this->resolveFBO (textureName)
		: this->getContext ().resolveTexture (textureName);

	    const auto it = this->m_textures.find (index);
	    const auto chain = std::make_shared<TextureChainEntry> (TextureChainEntry {
		.texture = texture,
		.next = it != this->m_textures.end () ? it->second : nullptr,
	    });

	    this->m_textures[index] = chain;
	} catch (std::runtime_error& ex) {
	    sLog.error ("Cannot resolve texture ", textureName, " for fragment shader ", ex.what ());
	    WPENGINE_HEALTH ("missing_asset", { { "kind", "texture" }, { "path", textureName }, { "message", WallpaperEngine::Health::brief (ex.what ()) } });
	}
    }

    for (const auto& [index, textureName] : this->m_pass.textures) {
	try {
	    auto texture = textureName.find ("_rt_") == 0 || textureName.find ("_alias_") == 0
		? this->resolveFBO (textureName)
		: this->getContext ().resolveTexture (textureName);

	    const auto it = this->m_textures.find (index);
	    const auto chain = std::make_shared<TextureChainEntry> (TextureChainEntry {
		.texture = texture,
		.next = it != this->m_textures.end () ? it->second : nullptr,
	    });

	    this->m_textures[index] = chain;
	} catch (std::runtime_error& ex) {
	    sLog.error ("Cannot resolve texture ", textureName, " for pass ", ex.what ());
	    WPENGINE_HEALTH ("missing_asset", { { "kind", "texture" }, { "path", textureName }, { "message", WallpaperEngine::Health::brief (ex.what ()) } });
	}
    }

    for (const auto& [index, userTexture] : this->m_pass.usertextures) {
	this->addUserTexture (index, userTexture, "pass");
    }

    // override any texture
    for (const auto& [index, textureName] : this->m_override.textures) {
	try {
	    auto texture = textureName.find ("_rt_") == 0 || textureName.find ("_alias_") == 0
		? this->resolveFBO (textureName)
		: this->getContext ().resolveTexture (textureName);

	    const auto it = this->m_textures.find (index);
	    const auto chain = std::make_shared<TextureChainEntry> (TextureChainEntry {
		.texture = texture,
		.next = it != this->m_textures.end () ? it->second : nullptr,
	    });

	    this->m_textures[index] = chain;
	} catch (std::runtime_error& ex) {
	    sLog.error ("Cannot resolve texture ", textureName, " for override ", ex.what ());
	    WPENGINE_HEALTH ("missing_asset", { { "kind", "texture" }, { "path", textureName }, { "message", WallpaperEngine::Health::brief (ex.what ()) } });
	}
    }

    for (const auto& [index, userTexture] : this->m_override.usertextures) {
	this->addUserTexture (index, userTexture, "override");
    }

    // binds are set last as they're the most important to be set
    for (const auto& [index, bind] : this->m_binds) {
	const auto texture = bind == "previous" ? nullptr : this->resolveFBO (bind);
	const auto it = this->m_textures.find (index);
	const auto chain = std::make_shared<TextureChainEntry> (TextureChainEntry {
	    .texture = texture,
	    .next = it != this->m_textures.end () ? it->second : nullptr,
	});

	this->m_textures[index] = chain;
    }

    // resolve the main texture
    std::shared_ptr<const TextureProvider> texture = this->resolveTexture (this->m_renderable.getTexture (), 0);
    // register all the texture uniforms with correct values
    this->addUniform ("g_Texture0", 0);
    this->addUniform ("g_Texture1", 1);
    this->addUniform ("g_Texture2", 2);
    this->addUniform ("g_Texture3", 3);
    this->addUniform ("g_Texture4", 4);
    this->addUniform ("g_Texture5", 5);
    this->addUniform ("g_Texture6", 6);
    this->addUniform ("g_Texture7", 7);
    this->addUniform ("g_TextureReductionScale", 1.0f);
    this->m_texture0Resolution = *texture->getResolution ();
    this->addUniform ("g_Texture0Resolution", &this->m_texture0Resolution);

    for (const auto& [textureIndex, expectedTexture] : this->m_textures) {
	std::ostringstream namestream;

	namestream << "g_Texture" << textureIndex << "Resolution";

	texture = this->resolveTexture (expectedTexture->texture, textureIndex, texture);
	this->addUniform (namestream.str (), texture->getResolution ());

	// WE's g_Texture<n>Texel (ids 0x49–0x52, GH 0x140002a20): (1 / width, 1 / height, width, height) of the
	// texture's storage (Inferred from model_vertex_v1.h's morph lookups)
	if (const glm::vec4* resolution = texture->getResolution (); resolution != nullptr && resolution->x > 0.0f
	    && resolution->y > 0.0f) {
	    auto& texel = this->m_textureTexels[textureIndex];
	    texel = glm::vec4 (1.0f / resolution->x, 1.0f / resolution->y, resolution->x, resolution->y);
	    this->addUniform ("g_Texture" + std::to_string (textureIndex) + "Texel", &texel);
	}
    }

    this->addUniform ("g_Texture0Resolution", &this->m_texture0Resolution);

    this->trackVideoTextures ();
}

void CPass::setupUniforms () {
    this->setupTextureUniforms ();

    const auto& renderable = this->m_renderable;
    const auto& scene = this->m_renderable.getScene ();
    const auto& sceneData = this->m_renderable.getScene ().getScene ();
    const auto& recorder = this->m_renderable.getScene ().getAudioContext ().getRecorder ();

    // lighting variables
    this->addUniform ("g_LightAmbientColor", sceneData.colors.ambient->value->getVec3 ());
    this->addUniform ("g_LightSkylightColor", sceneData.colors.skylight->value->getVec3 ());
    // the object's brightness, alpha and colour, bound to the live values: WE uploads them on every draw, so
    // keyframe animations, user properties and scripts reach the shader (taking the references' addresses —
    // passing the `const T&` itself picked the by-value overloads, which froze them at setup)
    this->addObjectUniform ("g_Brightness", &renderable.getBrightness ());
    this->addObjectUniform ("g_UserAlpha", &renderable.getUserAlpha ());
    this->addObjectUniform ("g_Alpha", &renderable.getAlpha ());
    this->addObjectUniform ("g_Color", &renderable.getColor ());
    this->addObjectUniform ("g_Color4", &renderable.getColor4 ());
    if (!this->m_uniforms.contains ("g_CompositeColor")) {
	this->addUniform ("g_CompositeColor", &renderable.getCompositeColor ());
    }
    // add some external variables
    this->addUniform ("g_Time", &this->getContext ().getContext ().shaderTime);
    this->addUniform ("g_Frametime", &this->getContext ().getContext ().frameTime);
    this->addUniform ("g_Daytime", &this->getContext ().getContext ().daytime);
    // add model-view-projection matrix
    this->addUniform ("g_ModelViewProjectionMatrixInverse", &this->m_modelViewProjectionMatrixInverse);
    this->addUniform ("g_ModelViewProjectionMatrix", &this->m_modelViewProjectionMatrix);
    this->addUniform ("g_EffectModelViewProjectionMatrix", &this->m_modelViewProjectionMatrix);
    this->addUniform ("g_ModelMatrix", &this->m_modelMatrix);
    this->addUniform ("g_EffectModelMatrix", &this->m_modelMatrix);
    // WE's uniform 0x19 (GH 0x14010a0e0 reads ctx +0xa30): the layer's world matrix, T · Rz · Ry · Rx · S with its
    // parents', which the layer's draw (GH 0x140214b50, vtable +0x80) stores at image +0x384 and GH 0x1402176a0 copies
    // for its effect passes. frame_builder (3516106265) reads the layer's scale from its columns. It was unregistered
    this->addUniform ("g_LayerModelMatrix", &this->m_layerModelMatrix);
    this->addUniform ("g_NormalModelMatrix", glm::identity<glm::mat3> ());
    this->addUniform ("g_ViewProjectionMatrix", &this->m_viewProjectionMatrix);
    this->addUniform ("g_PointerPosition", scene.getMousePosition ());
    this->addUniform ("g_PointerPositionLast", scene.getMousePositionLast ());
    this->addUniform ("g_PointerState", scene.getPointerState ());
    // the smoothed parallax position over the scene size, 0..1 (WE uniform 0x72, GH 0x14010a0e0; written by the
    // camera update GH 0x1401b8af0)
    this->addUniform ("g_ParallaxPosition", scene.getParallaxPosition ());
    // WE's uniforms 0x17/0x18 (GH 0x14031d9a0 reads ctx +0x9f0, case 0x18 its inverse): the effect pass's quad,
    // -1..1, onto the screen where the layer's texture lands. GH 0x140236630 writes it as the layer's MVP (image
    // +0x3fc, ctx +0x8f0 at the layer's draw GH 0x140233a10) with its x and y rows scaled by the layer's size / 2
    // (+0x3a4/+0x3a8 · 0.5): cursorripple, iris_movement and depthparallax take the pointer or the parallax into the
    // layer's own texture with the inverse
    this->addUniform ("g_EffectTextureProjectionMatrix", &this->m_effectTextureProjection);
    this->addUniform ("g_EffectTextureProjectionMatrixInverse", &this->m_effectTextureProjectionInverse);
    // one and half a pixel of the screen the scene shows on, in every pass and live (WE's cases 6 / 7 divide by the
    // window's size, render context +0x7c: CScene::getTexelSize)
    this->addUniform ("g_TexelSize", scene.getTexelSize ());
    this->addUniform ("g_TexelSizeHalf", scene.getTexelSizeHalf ());
    // the screen itself, (w, h, w / h): WE's case 8 reads the field the two above divide by
    this->addUniform ("g_Screen", scene.getScreen ());
    // common_depth.h's linearisation of the scene camera's depth buffer (Camera::getDepthLinearizeParams); a scene
    // has the one camera, so its perspective variant is the same. Guard: host_api_test volumetric_lights_glow
    this->addUniform ("g_DepthLinearizeParams", scene.getCamera ().getDepthLinearizeParams ());
    this->addUniform ("g_DepthLinearizeParamsPerspective", scene.getCamera ().getDepthLinearizeParams ());
    // left and right are their own channels (WE uniforms 0x69-0x6e read the left then the right half of the
    // 16/32/64-band buffers, GH 0x14010a0e0)
    using Audio::PlaybackRecorder;
    this->addUniform ("g_AudioSpectrum16Left", recorder.audio16 [PlaybackRecorder::Left], 16);
    this->addUniform ("g_AudioSpectrum16Right", recorder.audio16 [PlaybackRecorder::Right], 16);
    this->addUniform ("g_AudioSpectrum32Left", recorder.audio32 [PlaybackRecorder::Left], 32);
    this->addUniform ("g_AudioSpectrum32Right", recorder.audio32 [PlaybackRecorder::Right], 32);
    this->addUniform ("g_AudioSpectrum64Left", recorder.audio64 [PlaybackRecorder::Left], 64);
    this->addUniform ("g_AudioSpectrum64Right", recorder.audio64 [PlaybackRecorder::Right], 64);
}

void CPass::addAttribute (const std::string& name, GLint type, GLint elements, const GLuint* value) {
    const GLint id = glGetAttribLocation (this->m_programID, name.c_str ());

    if (id == -1) {
	return;
    }

    this->m_attribs.emplace_back (new AttribEntry (id, name, type, elements, value));
}

template <typename T> void CPass::addUniform (const std::string& name, UniformType type, T value) {
    GLint id = glGetUniformLocation (this->m_programID, name.c_str ());

    // parameter not found, can be ignored
    if (id == -1) {
	return;
    }

    // free the uniform that's already registered if it's there already
    const auto it = this->m_uniforms.find (name);

    if (it != this->m_uniforms.end ()) {
	delete it->second;
    }

    // build a copy of the value and allocate it somewhere
    T* newValue = new T (value);

    // uniform found, add it to the list
    this->m_uniforms.insert_or_assign (name, new UniformEntry (id, name, type, newValue, 1));
}

template <typename T> void CPass::addUniform (const std::string& name, UniformType type, T* value, int count) {
    // this version is used to reference to system variables so things like g_Time works fine
    GLint id = glGetUniformLocation (this->m_programID, name.c_str ());

    // parameter not found, can be ignored
    if (id == -1) {
	return;
    }

    // free the uniform that's already registered if it's there already

    if (const auto it = this->m_uniforms.find (name); it != this->m_uniforms.end ()) {
	delete it->second;
    }

    // uniform found, add it to the list
    this->m_uniforms.insert_or_assign (name, new UniformEntry (id, name, type, value, count));
}

template <typename T> void CPass::addUniform (const std::string& name, UniformType type, T** value) {
    // this version is used to reference to system variables so things like g_Time works fine
    const GLint id = glGetUniformLocation (this->m_programID, name.c_str ());

    // parameter not found, can be ignored
    if (id == -1) {
	return;
    }

    // free the uniform that's already registered if it's there already

    if (const auto it = this->m_uniforms.find (name); it != this->m_uniforms.end ()) {
	delete it->second;
    }

    // uniform found, add it to the list
    this->m_referenceUniforms.insert_or_assign (
	name, new ReferenceUniformEntry (id, name, type, reinterpret_cast<const void**> (value))
    );
}

namespace {
/** The GL type a ShaderVariable uploads as (0: none of the uniform types) */
GLenum glTypeOf (const ShaderVariable* variable) {
    if (variable->is<ShaderVariableFloat> ()) {
	return GL_FLOAT;
    }
    if (variable->is<ShaderVariableInteger> ()) {
	return GL_INT;
    }
    if (variable->is<ShaderVariableVector2> ()) {
	return GL_FLOAT_VEC2;
    }
    if (variable->is<ShaderVariableVector3> ()) {
	return GL_FLOAT_VEC3;
    }
    if (variable->is<ShaderVariableVector4> ()) {
	return GL_FLOAT_VEC4;
    }
    return 0;
}
} // namespace

template <typename T> void CPass::addObjectUniform (const std::string& name, const T* value) {
    // an effect's pass keeps a material constant its shader declares on an object uniform: WE's stock opacity effect
    // is `uniform float g_UserAlpha; // {"material":"alpha"}`, its slider multiplying the texel's alpha, where the
    // base image shaders declare the same uniform as the layer's "Alpha" (genericimage2). Bound to the layer's alpha
    // here, the effect did nothing (2325974975's "Hide" shows a `hide` opacity effect at 0.01 on its Time / Date
    // buttons and its arrow, and they stayed in view) and took the layer's alpha a second time (alpha² under an
    // opacity of 1). Inferred: the effect's slider would do nothing otherwise
    if (this->m_effectPass) {
	for (const auto* unit : { &this->m_shader->getVertex (), &this->m_shader->getFragment () }) {
	    for (const auto* parameter : unit->getParameters ()) {
		if (parameter->getName () == name && !parameter->getIdentifierName ().empty ()) {
		    return;
		}
	    }
	}
    }
    this->addUniform (name, value);
}

void CPass::setupShaderVariables () {
    // the types the linked program gives its uniforms. A shader's parameters are read from its source with every #if
    // branch: the vertex and fragment shaders may declare one material constant with different types in opposite
    // branches (stock clouds: `vec2 g_CloudSpeeds` in the vertex shader under PERSPECTIVE 0, `vec4` in the fragment
    // shader under PERSPECTIVE 1). WE reads the declarations of the source it compiles; here the one whose type the
    // program has is that one. The vertex one, found first, was uploaded as a vec2 into the vec4 (GL refused it: the
    // speed stayed 0 and 2290002190's clouds stood still)
    std::map<std::string, GLenum> types;
    GLint count = 0;
    glGetProgramiv (this->m_programID, GL_ACTIVE_UNIFORMS, &count);
    for (GLint i = 0; i < count; i++) {
	GLchar name[256];
	GLsizei length = 0;
	GLint size = 0;
	GLenum type = 0;
	glGetActiveUniform (this->m_programID, static_cast<GLuint> (i), sizeof (name), &length, &size, &type, name);
	types.emplace (std::string (name, static_cast<size_t> (length)), type);
    }
    const auto compiled = [&types] (const ShaderVariable* variable) {
	const auto it = types.find (variable->getName ());
	return it == types.end () || glTypeOf (variable) == 0 || it->second == glTypeOf (variable);
    };
    const auto pick = [&compiled] (ShaderVariable* vertex, ShaderVariable* fragment) {
	if (vertex != nullptr && fragment != nullptr && !compiled (vertex) && compiled (fragment)) {
	    return fragment;
	}
	return vertex == nullptr ? fragment : vertex;
    };

    for (const auto& cur : this->m_shader->getVertex ().getParameters ()) {
	if (!this->m_uniforms.contains (cur->getName ()) && compiled (cur)) {
	    this->addUniform (cur);
	}
    }

    for (const auto& cur : this->m_shader->getFragment ().getParameters ()) {
	if (!this->m_uniforms.contains (cur->getName ()) && compiled (cur)) {
	    this->addUniform (cur);
	}
    }

    // apply material pass constants (e.g. constantshadervalues from the material JSON)
    for (const auto& [name, value] : this->m_pass.constants) {
	const auto [vertex, fragment] = this->m_shader->findParameter (name);

	if (vertex == nullptr && fragment == nullptr) {
	    continue;
	}

	this->addUniform (pick (vertex, fragment), value->value.get ());
    }

    // apply override constants (highest priority, overrides both defaults and pass constants)
    for (const auto& [name, value] : this->m_override.constants) {
	const auto [vertex, fragment] = this->m_shader->findParameter (name);

	if (vertex == nullptr && fragment == nullptr) {
	    continue;
	}

	this->addUniform (pick (vertex, fragment), value->value.get ());
    }
}

// define some basic methods for the template
void CPass::addUniform (ShaderVariable* value) {
    // no need to re-implement this, call the version that takes a CDynamicValue as second parameter
    // and that handles casting and everything
    this->addUniform (value, value);
}

void CPass::addUniform (const ShaderVariable* value, const DynamicValue* setting) {
    if (value->is<ShaderVariableFloat> ()) {
	this->addUniform (value->getName (), &setting->getFloat ());
    } else if (value->is<ShaderVariableInteger> ()) {
	this->addUniform (value->getName (), &setting->getInt ());
    } else if (value->is<ShaderVariableVector2> ()) {
	this->addUniform (value->getName (), &setting->getVec2 ());
    } else if (value->is<ShaderVariableVector3> ()) {
	this->addUniform (value->getName (), &setting->getVec3 ());
    } else if (value->is<ShaderVariableVector4> ()) {
	this->addUniform (value->getName (), &setting->getVec4 ());
    } else {
	sLog.error ("Cannot convert setting dynamic value  to ", value->getName (), ". Using default value");
    }
}

void CPass::addUniform (const std::string& name, int value) { this->addUniform (name, UniformType::Integer, value); }

void CPass::addUniform (const std::string& name, const int* value, int count) {
    this->addUniform (name, UniformType::Integer, value, count);
}

void CPass::addUniform (const std::string& name, const int** value) {
    this->addUniform (name, UniformType::Integer, value);
}

void CPass::addUniform (const std::string& name, double value) { this->addUniform (name, UniformType::Double, value); }

void CPass::addUniform (const std::string& name, const double* value, int count) {
    this->addUniform (name, UniformType::Double, value, count);
}

void CPass::addUniform (const std::string& name, const double** value) {
    this->addUniform (name, UniformType::Double, value);
}

void CPass::addUniform (const std::string& name, float value) { this->addUniform (name, UniformType::Float, value); }

void CPass::addUniform (const std::string& name, const float* value, int count) {
    this->addUniform (name, UniformType::Float, value, count);
}

void CPass::addUniform (const std::string& name, const float** value) {
    this->addUniform (name, UniformType::Float, value);
}

void CPass::addUniform (const std::string& name, glm::vec2 value) {
    this->addUniform (name, UniformType::Vector2, value);
}

void CPass::addUniform (const std::string& name, const glm::vec2* value) {
    this->addUniform (name, UniformType::Vector2, value, 1);
}

void CPass::addUniform (const std::string& name, const glm::vec2** value) {
    this->addUniform (name, UniformType::Vector2, value, 1);
}

void CPass::addUniform (const std::string& name, glm::vec3 value) {
    this->addUniform (name, UniformType::Vector3, value);
}

void CPass::addUniform (const std::string& name, const glm::vec3* value) {
    this->addUniform (name, UniformType::Vector3, value, 1);
}

void CPass::addUniform (const std::string& name, const glm::vec3** value) {
    this->addUniform (name, UniformType::Vector3, value);
}

void CPass::addUniform (const std::string& name, const glm::vec4 value) {
    this->addUniform (name, UniformType::Vector4, value);
}

void CPass::addUniform (const std::string& name, const glm::vec4* value) {
    this->addUniform (name, UniformType::Vector4, value, 1);
}

void CPass::addUniform (const std::string& name, const glm::vec4** value) {
    this->addUniform (name, UniformType::Vector4, value);
}

void CPass::addUniform (const std::string& name, const glm::mat3& value) {
    this->addUniform (name, UniformType::Matrix3, value);
}

void CPass::addUniform (const std::string& name, const glm::mat3* value) {
    this->addUniform (name, UniformType::Matrix3, value, 1);
}

void CPass::addUniform (const std::string& name, const glm::mat3** value) {
    this->addUniform (name, UniformType::Matrix3, value);
}

void CPass::addUniform (const std::string& name, const glm::mat4 value) {
    this->addUniform (name, UniformType::Matrix4, value);
}

void CPass::addUniform (const std::string& name, const glm::mat4* value) {
    this->addUniform (name, UniformType::Matrix4, value, 1);
}

void CPass::addUniform (const std::string& name, const glm::mat4** value) {
    this->addUniform (name, UniformType::Matrix4, value);
}
