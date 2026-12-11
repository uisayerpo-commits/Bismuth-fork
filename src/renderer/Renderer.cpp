#include "Renderer.hpp"
#include <Geode/binding/EffectGameObject.hpp>
#include <Geode/binding/EnterEffectInstance.hpp>
#include <Geode/binding/EnterEffectObject.hpp>
#include <Geode/binding/ParticleGameObject.hpp>
#include <Geode/binding/GameToolbox.hpp>
#include <dlfcn.h>

// The GL headers of the build have GL_QUERY_RESULT but not this one, it is 0x8867 in OpenGL ES 3
#ifndef GL_QUERY_RESULT_AVAILABLE
#define GL_QUERY_RESULT_AVAILABLE 0x8867
#endif
#include <cstring>
#include <chrono>
#include <set>
#include <algorithm>
#include <cmath>
#include "Geode/cocos/CCDirector.h"
#include "Geode/cocos/kazmath/include/kazmath/mat4.h"
#include <common.hpp>
#include <algorithm>
#include <vector>
#include "Geode/cocos/robtop/keyboard_dispatcher/CCKeyboardDelegate.h"
#include "Geode/cocos/sprite_nodes/CCSpriteBatchNode.h"
#include "GroupManager.hpp"
#include "HotKey.hpp"
#include "ObjectBatchNode.hpp"
#include "SpriteMeshDictionary.hpp"
#include "ccTypes.h"
#include "common.hpp"
#include "glm/fwd.hpp"
#include "math/ConvexPolygon.hpp"
#include "math/Line.hpp"
#include <Geode/Enums.hpp>
#include <Geode/binding/GJBaseGameLayer.hpp>
#include <Geode/binding/GameObject.hpp>
#include <Geode/binding/RingObject.hpp>
#include <BProfiler.hpp>
#include "profiler.hpp"

using namespace geode::prelude;

static Renderer* currentRenderer;

static bool debugToolsEnabled() {
    return Mod::get()->getSettingValue<bool>("ingame_enable");
}

Renderer::~Renderer() { terminate(); }

static std::string byteSizeToString(usize size) {
    std::string unit = "B";
    double dsize = size;
    if (dsize > 1000.0) { dsize /= 1000.0; unit = "kB"; }
    if (dsize > 1000.0) { dsize /= 1000.0; unit = "MB"; }
    return fmt::format("{:.3f}{}", dsize, unit);
}

class FinishNode : public CCNode {
public:
    void draw() {
        if (currentRenderer)
            currentRenderer->finish();        
    }
};

bool Renderer::init(PlayLayer* layer, CCArray* levelObjects) {
    if (currentRenderer)
        return false;

    this->layer = layer;

    // Read first, everything below may want to log
    bismuth::debugTools = Mod::get()->getSettingValue<bool>("ingame_enable");

    if (!Mod::get()->getSettingValue<bool>("enabled"))
        return false;

    // The renderer needs OpenGL 4.3 (compute shaders). When the GPU can't do that
    // the game just keeps using its own renderer instead of crashing.
    if (!bgl::init())
        return false;

    // From here on the renderer is "current". Everything below that can fail has to
    // return before anything is added to the scene, the destructor cleans up the rest.
    currentRenderer = this;

#ifdef GEODE_ANDROID
    es::loadTimerQueries();
    geode::log::info("[perf] GPU timer queries: {}", es::timerQueriesAvailable ? "available" : "not supported by this GPU");
#endif
    glGenQueries(1, &timeElapsedQuery);
    glGenQueries(6, &perfGpuQuery[0][0]);

    ingameEnableDisable = Mod::get()->getSettingValue<bool>("ingame_enable");
    showRuntimeObjects  = Mod::get()->getSettingValue<bool>("show_runtime_objects");
    optVisibility       = Mod::get()->getSettingValue<bool>("opt_visibility");
    optRotation         = Mod::get()->getSettingValue<bool>("opt_rotation");
    optMove             = Mod::get()->getSettingValue<bool>("opt_move");
    optDecoRemoval      = Mod::get()->getSettingValue<bool>("opt_deco_removal");
    hideHighDetailInLDM = Mod::get()->getSettingValue<bool>("hide_high_detail_in_ldm");
    visParticles        = Mod::get()->getSettingValue<bool>("vis_particles");
    particleUpdateHz    = (int)Mod::get()->getSettingValue<int64_t>("particle_update_hz");
    scaleTriggers       = Mod::get()->getSettingValue<bool>("scale_triggers");
    visPreUpdate        = Mod::get()->getSettingValue<bool>("vis_pre_update");
    visEnterArea        = Mod::get()->getSettingValue<bool>("vis_enter_area");
    tintOnGPU           = Mod::get()->getSettingValue<bool>("tint_triggers");
    fadeOnGPU           = Mod::get()->getSettingValue<bool>("fade_triggers");
    useActiveColors     = Mod::get()->getSettingValue<bool>("active_colors");
    cullBlackBlending   = Mod::get()->getSettingValue<bool>("cull_black_blending");
    hideDisabledParticles = Mod::get()->getSettingValue<bool>("hide_disabled_particles");
    keepOptimizationsInDebug = Mod::get()->getSettingValue<bool>("debug_keep_optimizations");
    blog::info(
        "Optimizations active: {} (visibility {}, rotation {}, move {}, deco removal {})",
        useOptimizations(), useOptVisibility(), useOptRotation(), useOptMove(), useOptDecoRemoval()
    );

    // The game keeps Low Detail Mode on the layer
    bool lowDetailMode = layer->m_lowDetailMode;

    blog::info("OpenGL Version: {}", (const char*)glGetString(GL_VERSION));

    auto tcache = cocos2d::CCTextureCache::get();
    // TODO: Add text sheet
    spriteSheets[(i32)SpriteSheet::GAME_1]   = tcache->addImage("GJ_GameSheet.png", false);
    spriteSheets[(i32)SpriteSheet::GAME_2]   = tcache->addImage("GJ_GameSheet02.png", false);
    spriteSheets[(i32)SpriteSheet::PARTICLE] = tcache->addImage("GJ_ParticleSheet.png", false);
    spriteSheets[(i32)SpriteSheet::GLOW]     = tcache->addImage("GJ_GameSheetGlow.png", false);
    spriteSheets[(i32)SpriteSheet::FIRE]     = tcache->addImage("FireSheet_01.png", false);
    spriteSheets[(i32)SpriteSheet::PIXEL]    = tcache->addImage("PixelSheet_01.png", false);

    SpriteMeshDictionary::loadFromFile("spriteMeshes.json");

    if (!groupManager.initWithObjects(levelObjects))
        return false;

    // ObjectSorter sorter;

    std::vector<GameObject*> objects;
    objects.reserve(levelObjects->count());

    blog::info("Level contains {} object(s)", levelObjects->count());
    blog::info("Low Detail Mode: {}", lowDetailMode);
    {
        usize highDetail = 0, disabled = 0, groupDisabled = 0;
        for (auto object : CCArrayExt<GameObject*>(levelObjects)) {
            if (object->m_isHighDetail) highDetail++;
            if (object->m_isDisabled || object->m_isDisabled2) disabled++;
            if (object->m_isGroupDisabled) groupDisabled++;
        }
        blog::info("High detail objects: {}, disabled: {}, group disabled: {}", highDetail, disabled, groupDisabled);
    }
    {
        // The particle objects (id 2065), updateDisabledParticles looks after the ones a toggle trigger turns off
        particleObjects.clear();
        particlesHiddenByUs.clear();
        particleGroupsChanged = true;
        usize startDisabled = 0;
        for (auto object : CCArrayExt<GameObject*>(levelObjects)) {
            if (object->m_objectID != 2065)
                continue;
            if (auto particle = typeinfo_cast<ParticleGameObject*>(object)) {
                particleObjects.push_back(particle);
                if (object->m_isGroupDisabled)
                    startDisabled++;
            }
        }
        geode::log::info("[particles] {} particle objects, {} start turned off by a toggle trigger", particleObjects.size(), startDisabled);
    }
    {
        // Area effect triggers (ids 3006 to 3010) are not supported yet, this shows what a level asks of them
        usize areaCounts[5] = {};
        std::vector<std::string> areaLines;
        for (auto object : CCArrayExt<GameObject*>(levelObjects)) {
            int id = object->m_objectID;
            if (id < 3006 || id > 3010)
                continue;

            areaCounts[id - 3006]++;
            auto effect = typeinfo_cast<EffectGameObject*>(object);
            if (effect && areaLines.size() < 24) {
                auto group = layer->getGroup(effect->m_targetGroupID);
                areaLines.push_back(fmt::format(
                    "trigger id {} targets group {} ({} objects), center group {}",
                    id, (int)effect->m_targetGroupID, group ? (int)group->count() : 0, (int)effect->m_centerGroupID
                ));
            }
        }
        blog::info(
            "[area] triggers by id: 3006 {}, 3007 {}, 3008 {}, 3009 {}, 3010 {}",
            areaCounts[0], areaCounts[1], areaCounts[2], areaCounts[3], areaCounts[4]
        );
        for (auto& line : areaLines)
            blog::info("[area] {}", line);
    }
    blog::info("Sorting objects...");
    for (auto object : CCArrayExt<GameObject*>(levelObjects)) {
        if (object == layer->m_anticheatSpike) {
            DEBUG_LOG("- anti-cheat spike");
            continue;
        }

        if (object->isTrigger() || object->m_isHide)
            continue;

        // Low Detail Mode hides high detail objects in the game, so they are not drawn here either
        if (lowDetailMode && hideHighDetailInLDM && object->m_isHighDetail)
            continue;

        DEBUG_LOG("- {}, id: {}", (void*)object, object->m_objectID);
        DEBUG_LOG("  - zlayer: {}", zLayerAsString(object->getObjectZLayer()));
        DEBUG_LOG("  - zorder: {}", object->getObjectZOrder());
        DEBUG_LOG("  - blending: {}", object->m_baseOrDetailBlending);
        DEBUG_LOG("  - spritesheet: {}", object->getParentMode());
        DEBUG_LOG("  - glowColorIsLBG: {}", object->m_glowColorIsLBG);
        DEBUG_LOG("  - customGlowColor: {}", object->m_customGlowColor);
        DEBUG_LOG("  - opacityMod: {}", object->m_opacityMod);
        DEBUG_LOG("  - isDecoration2: {}", object->m_isDecoration2);
        DEBUG_LOG("  - colorSprite: {}", object->m_colorSprite);
        DEBUG_LOG("  - activeMainColorID: {}", object->m_activeMainColorID);
        DEBUG_LOG("  - activeDetailColorID: {}", object->m_activeDetailColorID);
        if (object->m_baseColor && object->m_baseColor->m_usesHSV)
            DEBUG_LOG("  - baseHSV: {} {} {} {} {}", object->m_baseColor->m_hsv.h, object->m_baseColor->m_hsv.s, object->m_baseColor->m_hsv.v, object->m_baseColor->m_hsv.absoluteSaturation, object->m_baseColor->m_hsv.absoluteBrightness);
        if (object->m_detailColor && object->m_detailColor->m_usesHSV)
            DEBUG_LOG("  - detailHSV: {} {} {} {} {}", object->m_detailColor->m_hsv.h, object->m_detailColor->m_hsv.s, object->m_detailColor->m_hsv.v, object->m_detailColor->m_hsv.absoluteSaturation, object->m_detailColor->m_hsv.absoluteBrightness);
        if (object->getHasRotateAction())
            DEBUG_LOG("  - rotationDelta: {}", ((EnhancedGameObject*)object)->m_rotationDelta);

        objects.push_back(object);
    }

    blog::info("Generating static rendering buffer....");

    renderedGameObjectCount = objects.size();
    
    if (!generateStaticRenderingBuffer(objects))
        return false;

    u32 groupCombCount = groupManager.getGroupCombinationCount();
    blog::info("{} group combinations detected", groupCombCount);

    blog::info("Compiling shaders...");

    std::map<std::string, std::string> shaderMacroVariables;

    shaderMacroVariables["TOTAL_OBJECT_COUNT"] = std::to_string(renderedGameObjectCount == 0 ? 1 : renderedGameObjectCount);
    shaderMacroVariables["GROUP_ID_LIMIT"]     = std::to_string(groupCombCount);
    // Not in measuring mode (debug tools + keep optimizations): the counters would skew the numbers
    if (bismuth::debugTools && !keepOptimizationsInDebug)
        shaderMacroVariables["BISMUTH_DIAGNOSTICS"] = "1"; // see objectCulling.comp

    {
        // Always written with a '.', the shader language wants a float literal whatever the locale is
        double glowStrength = std::clamp(Mod::get()->getSettingValue<double>("glow_strength"), 0.0, 1.0);
        shaderMacroVariables["GLOW_STRENGTH"] = fmt::format("{:.3f}", glowStrength);
    }

    // The shaders are compiled before the vertex data is generated. If the GPU or
    // driver can't handle them there is no reason to do the expensive part.
    shader = Shader::create("objectDrawing.vert", "objectDrawing.frag", shaderMacroVariables);
    if (!shader)
        return false;

    // The samplers never change, so they are set once here and not before every layer.
    // Setting a uniform needs the shader in use, which would confuse the engine's idea of the
    // current shader, so the one that is current now is put back.
    {
        GLint previousProgram = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &previousProgram);

        shader->setInt(shader->location("u_spriteSheetTexture"), 0);
        shader->setInt(shader->location("u_rawSpriteTexture"), RAW_SPRITE_TEXTURE_UNIT);

        glUseProgram(previousProgram);
    }

    // The culling is done in 3 passes (see headers/workGroupBuffer.h), one program for each
    auto cullingPassMacros = [&](const char* pass) {
        auto macros = shaderMacroVariables;
        macros["CULLING_PASS"] = pass;
        return macros;
    };

    cullingComputeShader = Shader::createCompute("objectCulling.comp", cullingPassMacros("1"));
    cullingScanShader    = Shader::createCompute("objectCulling.comp", cullingPassMacros("2"));
    cullingCopyShader    = Shader::createCompute("objectCulling.comp", cullingPassMacros("3"));
    if (!cullingComputeShader || !cullingScanShader || !cullingCopyShader) {
        blog::error("the object culling compute shaders failed to compile, falling back to the vanilla renderer");
        return false;
    }

    colorChannelBufferObject = Buffer::createDynamicDraw("Color channel buffer", sizeof(ColorChannelBuffer) + PULSE_ENTRY_CAPACITY * PULSE_ENTRY_WORDS * sizeof(u32));
    if (!colorChannelBufferObject)
        return false;

    // Zero filled, the channels the level doesn't use are never written to
    colorChannelBuffer = makeUnique<ColorChannelBuffer>();
    colorChannelBufferObject->write(colorChannelBuffer.get(), sizeof(ColorChannelBuffer));

    gameStateBuffer = Buffer::createDynamicDraw("Game state buffer", sizeof(GameStateBuffer));
    if (!gameStateBuffer)
        return false;

    // Zero filled, no area tint instances until the game has some
    tintData = makeUnique<TintBuffer>();
    std::memset(tintData.get(), 0, sizeof(TintBuffer));
    setupLighterColor();
    tintBufferObject = Buffer::createDynamicDraw("Area tint buffer", sizeof(TintBuffer));
    if (!tintBufferObject)
        return false;
    tintBufferObject->write(tintData.get(), sizeof(TintBuffer));
    tintFrameCount = 0;
    tintUploadedCount = 0;
    fadeFrameCount = 0;
    fadeUploadedCount = 0;
    logTintSelfTest();

    blog::info("Generating vertex buffer...");

    for (auto& value : colorChannelsIsBlending)
        value = false;

    fetchBlendingStates();

    for (auto object : objects)
        objectBatch.writeGameObject(object);

    if (!objectBatch.finishWriting())
        return false;

    // Everything that can fail is done, now it is safe to touch the scene
    generateBatchNodes();

    // What was in the level when it loaded, to tell it from what the game makes later
    initialObjects.clear();
    initialObjects.reserve(levelObjects->count());
    for (auto object : CCArrayExt<GameObject*>(levelObjects))
        initialObjects.insert(object);

    batchChildCounts.clear();
    if (layer->m_batchNodes) {
        for (auto node : CCArrayExt<CCNode*>(layer->m_batchNodes))
            batchChildCounts[node] = node->getChildrenCount();
    }

    // The debug text is only there with the debug tools on, otherwise it would be 3 more nodes to draw
    if (bismuth::debugTools && !keepOptimizationsInDebug) {
        debugText = CCLabelBMFont::create("", "chatFont.fnt");
        debugTextOutline1 = CCLabelBMFont::create("", "chatFont.fnt");
        debugTextOutline2 = CCLabelBMFont::create("", "chatFont.fnt");

        debugTextOutline1->setColor({0, 0, 0});
        debugTextOutline1->setOpacity(200);
        debugTextOutline2->setColor({0, 0, 0});
        debugTextOutline2->setOpacity(200);

        debugText->setAnchorPoint(CCPoint(0, 1));
        debugText->setPosition(1, CCDirector::get()->getWinSize().height - 8);
        debugText->setScale(0.5);
        layer->addChild(debugText, 1000);

        debugTextOutline1->setAnchorPoint(CCPoint(0, 1));
        debugTextOutline1->setPosition(1 - 0.5, CCDirector::get()->getWinSize().height - 8 - 0.5);
        debugTextOutline1->setScale(0.5);
        layer->addChild(debugTextOutline1, 999);

        debugTextOutline2->setAnchorPoint(CCPoint(0, 1));
        debugTextOutline2->setPosition(1 + 0.5, CCDirector::get()->getWinSize().height - 8 + 0.5);
        debugTextOutline2->setScale(0.5);
        layer->addChild(debugTextOutline2, 999);
    }

    /*
    if (useOptimizations()) {
        // I hope this doesn't cause any issues
        for (auto& group : layer->m_optimizedGroups) {
            if (group)
                group->release();
            group = nullptr;
        }
    }
    */

    setZOrder(-99999);
    setEnabled(true);

    rendererStartTime = getTime();

    // The node is owned by the object layer. It used to be leaked, it never got autoreleased.
    auto finishNode = new FinishNode;
    finishNode->autorelease();
    layer->m_objectLayer->addChild(finishNode, 99999);

    reset();

    blog::info("Renderer initialized");
    return true;
}

void Renderer::generateBatchNodes() {
    for (const auto& id : objectBatch.getUsedLayerIds()) {
        auto batchNode = ObjectBatchNode::create(id);
        if (!batchNode)
            continue;

        /*
            Each layer is drawn at the place of the game's own batch node for it, so the layers
            end up in the same order as in the game. The game numbers its z layers so that the
            additive layer of a normal layer (odd number) is the next number, so if there is no node
            for exactly this layer the one of the neighbouring number is tried. The last resort is the
            node of the other blending state of the same layer.
        */
        auto find = [&](i32 zLayer, bool blending) {
            LayerKey key = id;
            key.zlayer = (ZLayer)zLayer;
            key.blending = blending;
            return getSpriteBatchNodeWithLayerId(key);
        };

        i32 z = (i32)id.zlayer;
        bool odd = (z % 2) != 0;

        const char* how = "the game's node for this layer";
        auto node = find(z, id.blending);

        if (!node) {
            how = "the game's node for the neighbouring layer number";
            if (id.blending && odd)
                node = find(z + 1, true);
            else if (!id.blending && !odd)
                node = find(z - 1, false);
        }

        if (!node) {
            how = "borrowed from the other blending state";
            node = find(z, !id.blending);
        }

        if (!node) {
            blog::info("[layers] {}: no game batch node found, skipped", id.toString());
            continue;
        }

        blog::info("[layers] {}: node z order {} ({})", id.toString(), node->getZOrder(), how);

        layer->m_objectLayer->addChild(batchNode, node->getZOrder());
        batchNodes.push_back(batchNode);
    }
}

void Renderer::terminate() {
    if (timeElapsedQuery) {
        glDeleteQueries(1, &timeElapsedQuery);
        timeElapsedQuery = 0;
    }
    if (perfGpuQuery[0][0]) {
        glDeleteQueries(6, &perfGpuQuery[0][0]);
        for (int k = 0; k < 2; k++)
            for (int i = 0; i < 3; i++)
                perfGpuQuery[k][i] = 0;
    }

    Shader** shaders[] = { &shader, &basicShader, &cullingComputeShader, &cullingScanShader, &cullingCopyShader };
    for (Shader** s : shaders) {
        if (*s)
            Shader::destroy(*s);
        *s = nullptr;
    }

    Buffer** buffers[] = { &colorChannelBufferObject, &srbBuffer, &gameStateBuffer, &tintBufferObject };
    for (Buffer** b : buffers) {
        if (*b)
            Buffer::destroy(*b);
        *b = nullptr;
    }

    // A renderer whose init() failed because another one already exists must
    // not clear the pointer of the one that is actually in use.
    if (currentRenderer == this)
        currentRenderer = nullptr;

    blog::info("Renderer terminated");
}

void Renderer::logDiagnostics() {
    std::string glErrors;
    for (int i = 0; i < 8; i++) {
        GLenum error = glGetError();
        if (error == GL_NO_ERROR)
            break;
        glErrors += fmt::format(" 0x{:x}", (u32)error);
    }

    // How many group combinations are hidden, fully visible or fading
    u32 hiddenGroups = 0, visibleGroups = 0, fadingGroups = 0;
    for (const auto& state : groupManager.getGroupStates()) {
        if (state.opacity < 0.01f)
            hiddenGroups++;
        else if (state.opacity > 0.99f)
            visibleGroups++;
        else
            fadingGroups++;
    }

    u32 visibleChannels = 0;
    if (colorChannelBuffer) {
        for (const auto& color : colorChannelBuffer->u_channelColors) {
            if (color.a > 0)
                visibleChannels++;
        }
    }

    auto stats = objectBatch.readDrawStats();

    u32 gpu[DIAGNOSTICS_COUNTER_COUNT];
    objectBatch.readDiagnostics(gpu);

    // Group states: NaN or infinity stays forever (the transforms are multiplied together), and
    // a transform that collapsed to nothing makes its objects invisible
    u32 brokenGroups = 0, collapsedGroups = 0, farGroups = 0;
    for (const auto& state : groupManager.getGroupStates()) {
        float values[] = {
            state.offset.x, state.offset.y,
            state.localTransform[0][0], state.localTransform[0][1], state.localTransform[1][0], state.localTransform[1][1],
            state.positionalTransform[0][0], state.positionalTransform[0][1], state.positionalTransform[1][0], state.positionalTransform[1][1]
        };

        bool finite = true;
        for (float value : values)
            finite = finite && std::isfinite(value);

        if (!finite) {
            brokenGroups++;
            continue;
        }

        if (std::abs(glm::determinant(state.localTransform)) < 0.000001f || std::abs(glm::determinant(state.positionalTransform)) < 0.000001f)
            collapsedGroups++;
        if (std::abs(state.offset.x) > 100000.f || std::abs(state.offset.y) > 100000.f)
            farGroups++;
    }

    u32 darkChannels = 0, brightChannels = 0;
    if (colorChannelBuffer) {
        for (const auto& color : colorChannelBuffer->u_channelColors) {
            if (color.a == 0)
                continue;
            u32 brightest = std::max(color.r, std::max(color.g, color.b));
            if (brightest < 16)
                darkChannels++;
            else if (brightest > 128)
                brightChannels++;
        }
    }

    i32 framebuffer = 0, viewport[4] = { 0, 0, 0, 0 };
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    glGetIntegerv(GL_VIEWPORT, viewport);

    blog::info(
        "[diag] t={:.1f} dead={} | camera pos=({:.1f}, {:.1f}) size=({:.1f}, {:.1f}) right=({:.2f}, {:.2f}) up=({:.2f}, {:.2f}) | mvp: {:.5f} {:.5f} {:.3f} {:.3f}",
        gameState.u_timer, (gameState.u_gameStateFlags & GAME_STATE_IS_PLAYER_DEAD) != 0,
        gameState.u_cameraPosition.x, gameState.u_cameraPosition.y,
        gameState.u_cameraSize.x, gameState.u_cameraSize.y,
        gameState.u_cameraRight.x, gameState.u_cameraRight.y,
        gameState.u_cameraUp.x, gameState.u_cameraUp.y,
        gameState.u_mvp[0][0], gameState.u_mvp[1][1], gameState.u_mvp[3][0], gameState.u_mvp[3][1]
    );
    blog::info(
        "[diag] groups: {} hidden, {} visible, {} fading, {} with NaN/inf, {} collapsed, {} far away | channels with alpha: {} ({} dark, {} bright) | commands: {} ({} not empty), {} indices, largest {} | GL errors:{}",
        hiddenGroups, visibleGroups, fadingGroups, brokenGroups, collapsedGroups, farGroups,
        visibleChannels, darkChannels, brightChannels,
        stats.commands, stats.nonEmptyCommands, stats.indices, stats.largestCommand,
        glErrors.empty() ? " none" : glErrors
    );
    // The most used color channels, with the color the CPU uploaded for them
    auto topChannels = [&](u32 base) {
        std::vector<std::pair<u32, u32>> used; // count, channel
        for (u32 channel = 0; channel < COLOR_CHANNEL_COUNT; channel++) {
            if (gpu[base + channel] > 0)
                used.push_back({ gpu[base + channel], channel });
        }
        std::sort(used.begin(), used.end(), [](auto& a, auto& b) { return a.first > b.first; });

        std::string text;
        for (usize i = 0; i < used.size() && i < 6; i++) {
            auto& color = colorChannelBuffer->u_channelColors[used[i].second];
            text += fmt::format(" [ch {} x{} rgba {},{},{},{}]", used[i].second, used[i].first, (u32)color.r, (u32)color.g, (u32)color.b, (u32)color.a);
        }
        return text.empty() ? std::string(" none") : text;
    };

    blog::info(
        "[diag] alpha 0 because of (can overlap): channel alpha {}, group opacity {}, object opacity {} | only the channel alpha: {}, only the group: {}, only the object: {}",
        gpu[8], gpu[9], gpu[10], gpu[11], gpu[12], gpu[13]
    );
    blog::info("[diag] channels of drawn sprites:{}", topChannels(DIAGNOSTICS_DRAWN_CHANNEL_BASE));
    blog::info("[diag] channels of sprites with alpha 0:{}", topChannels(DIAGNOSTICS_HIDDEN_CHANNEL_BASE));
    blog::info(
        "[diag] GPU sprites: {} on screen = {} drawn + {} alpha 0 + {} NaN/inf | of the drawn: {} almost black, {} bright, {} collapsed transform, average alpha {:.2f} | framebuffer {}, viewport {}x{}",
        gpu[0], gpu[6], gpu[1], gpu[2], gpu[3], gpu[4], gpu[7],
        gpu[6] > 0 ? (gpu[5] / 1000.0 / gpu[6]) : 0.0,
        framebuffer, viewport[2], viewport[3]
    );
}

/*
    The game's own batch nodes are hidden while the renderer is on (it draws their objects
    itself, from the list it made when the level loaded). Objects the game creates later,
    like the practice mode checkpoints, are not in that list, so they would be hidden too.
    They are moved to a node of their own that is next to the hidden one and is visible.
*/
void Renderer::adoptRuntimeObject(GameObject* object) {
    if (!enabled || !showRuntimeObjects || !object || !layer)
        return;

    auto parent = typeinfo_cast<CCSpriteBatchNode*>(object->getParent());
    if (!parent || !parent->getTexture() || !object->getTexture())
        return;

    // The game's batch nodes are hidden while the renderer is on. Anything in a node that is visible
    // (for instance the nodes this function makes) is fine as it is.
    if (parent->isVisible() || object->getTexture()->getName() != parent->getTexture()->getName())
        return;

    auto grandParent = parent->getParent();
    if (!grandParent)
        return;

    auto& overlay = runtimeObjectNodes[parent];
    if (!overlay) {
        overlay = CCSpriteBatchNode::createWithTexture(parent->getTexture(), 16);
        if (!overlay) {
            runtimeObjectNodes.erase(parent);
            return;
        }
        overlay->setBlendFunc(parent->getBlendFunc());
        grandParent->addChild(overlay, parent->getZOrder());
    }

    blog::info("[runtime] showing object {} (z order {}) that the game made after the level loaded", object->m_objectID, object->getZOrder());

    Ref<GameObject> keepAlive = object;
    int zOrder = object->getZOrder();
    object->removeFromParentAndCleanup(false);
    overlay->addChild(object, zOrder);
}

/*
    Looks for objects the game made after the level loaded without depending on which function made
    them: when the number of children of one of the game's batch nodes changes, the node is checked for
    objects that were not in the level when it loaded.
*/
void Renderer::adoptNewRuntimeObjects() {
    if (!enabled || !showRuntimeObjects || !layer || !layer->m_batchNodes)
        return;

    std::vector<GameObject*> found;

    for (auto node : CCArrayExt<CCNode*>(layer->m_batchNodes)) {
        u32 count = node->getChildrenCount();

        auto known = batchChildCounts.find(node);
        if (known != batchChildCounts.end() && known->second == count)
            continue;

        blog::info("[runtime] a game batch node now has {} children (was {})", count, known != batchChildCounts.end() ? (i64)known->second : (i64)-1);
        batchChildCounts[node] = count;

        auto children = node->getChildren();
        if (!children)
            continue;

        for (auto child : CCArrayExt<CCNode*>(children)) {
            auto object = typeinfo_cast<GameObject*>(child);
            if (object && !initialObjects.contains(object))
                found.push_back(object);
        }
    }

    // Moved after the loop, moving a child changes the array that was looped over
    for (auto object : found)
        adoptRuntimeObject(object);
}

void Renderer::prepareShaderUniforms() {
    kmMat4 matrixP;
	kmMat4 matrixMV;
	kmMat4 matrixMVP;
	
	kmGLGetMatrix(KM_GL_PROJECTION, &matrixP);
	kmGLGetMatrix(KM_GL_MODELVIEW, &matrixMV);
	
	kmMat4Multiply(&matrixMVP, &matrixP, &matrixMV);

    // shader->setTextureArray("u_spriteSheets", (i32)SpriteSheet::COUNT, spriteSheets);

    (kmMat4&)gameState.u_mvp = matrixMVP;
    gameState.u_timer = gameTimer;
    gameState.u_cameraViewSize = glm::vec2(layer->m_cameraWidth, layer->m_cameraHeight);
    auto winsize = CCDirector::get()->getWinSize();
    gameState.u_winSize = glm::vec2(winsize.width, winsize.height);
    gameState.u_screenRight = CCDirector::get()->getScreenRight();
    gameState.u_cameraUnzoomedX = layer->m_cameraUnzoomedX;
    ccColor3B specialLightBG = GameToolbox::transformColor(layer->m_effectManager->activeColorForIndex(COLOR_CHANNEL_BG), 0.0, -0.2, 0.2);
    gameState.u_specialLightBGColor = ccColor3BToGLM(specialLightBG);

    auto winSize = CCDirector::get()->getWinSize();

    vec2 cameraBottomLeft  = ccPointToGLM(layer->m_objectLayer->convertToNodeSpace({0, 0}));
    vec2 cameraBottomRight = ccPointToGLM(layer->m_objectLayer->convertToNodeSpace({winSize.width, 0}));
    vec2 cameraTopLeft     = ccPointToGLM(layer->m_objectLayer->convertToNodeSpace({0, winSize.height}));

    vec2 cameraRight = cameraBottomRight - cameraBottomLeft;
    vec2 cameraUp    = cameraTopLeft     - cameraBottomLeft;

    gameState.u_cameraPosition = cameraBottomLeft;

    gameState.u_cameraRight = glm::normalize(cameraRight);
    gameState.u_cameraUp    = glm::normalize(cameraUp);

    gameState.u_cameraSize = { glm::length(cameraRight), glm::length(cameraUp) };

    gameState.u_gameStateFlags = 0;
    if (layer->m_player1->m_isDead)
        gameState.u_gameStateFlags |= GAME_STATE_IS_PLAYER_DEAD;

    if (collectDiagnostics)
        gameState.u_gameStateFlags |= GAME_STATE_COLLECT_DIAGNOSTICS;

    if (cullBlackBlending)
        gameState.u_gameStateFlags |= GAME_STATE_CULL_BLACK_BLENDING;

    if (layer->m_skipAudioStep)
        gameState.u_audioScale = FMODAudioEngine::sharedEngine()->getMeteringValue();
    else
        gameState.u_audioScale = layer->m_audioEffectsLayer->m_audioScale;
    
    if (layer->m_isSilent || (layer->m_isPracticeMode && !layer->m_practiceMusicSync))
        gameState.u_audioScale = 0.5;

    gameStateBuffer->write(&gameState, sizeof(gameState));

    // The area tint and fade instances captured this frame. Nothing is written while there are none, and the
    // frame after the last one went away writes the zero count.
    bool tintOrFadeUsed = tintFrameCount > 0 || fadeFrameCount > 0;
    bool tintOrFadeWas = tintUploadedCount > 0 || fadeUploadedCount > 0;
    if (tintBufferObject && tintData && (tintOrFadeUsed || tintOrFadeWas)) {
        tintData->u_tintCount = tintFrameCount;
        tintData->u_fadeCount = fadeFrameCount;

        // The game's table of random numbers (variance), the shader reads the index of every object
        if (tintOrFadeUsed) {
            static_assert(sizeof(tintData->u_tintVariance) == TINT_VARIANCE_COUNT * sizeof(float), "variance table size");
            std::memcpy(tintData->u_tintVariance, layer->m_varianceValues.data(), TINT_VARIANCE_COUNT * sizeof(float));
        }

        tintBufferObject->write(tintData.get(), sizeof(TintBuffer));
        tintUploadedCount = tintFrameCount;
        fadeUploadedCount = fadeFrameCount;
    }
}

void Renderer::prepareColorChannelBuffer() {
    auto timer = BProfiler::start("Generate color channel buffer");
    PROFILER_PUSH("Renderer::prepareColorChannelBuffer");

    auto effectManager = layer->m_effectManager;

    for (usize i = 0; i < effectManager->m_colorActionSpriteVector.size(); i++) {
        auto sprite = effectManager->m_colorActionSpriteVector[i];
        if (sprite == nullptr)
            continue;

        i64 id = (i64)sprite->m_colorID;
        if (id < 0 || id >= COLOR_CHANNEL_COUNT)
            continue;

        auto& channelColor = colorChannelBuffer->u_channelColors[id];
        channelColor.r = sprite->m_color.r;
        channelColor.g = sprite->m_color.g;
        channelColor.b = sprite->m_color.b;
        channelColor.a = (u8)sprite->m_opacity;

        // The game draws with activeColorForIndex, which also has the pulses that copy the color of another
        // channel. The color of the sprite doesn't have them, so the bricks of a level pulsing like that stay white.
        // activeColorForIndex gives black for 1010, white for 1011 and 0, and else the 3 bytes at 0x143 of the
        // color sprite. Reading them here saves a call and a lookup for every channel every frame. The first
        // frame checks that this gives the same as the game's function.
        ccColor3B activeColor;
        if (id == 1010) {
            activeColor = { 0, 0, 0 };
        } else if (id == 1011 || id == 0) {
            activeColor = { 255, 255, 255 };
        } else {
            std::memcpy(&activeColor, (const char*)sprite + 0x143, sizeof(activeColor));
        }

        if (!activeColorDirect || !activeColorChecked) {
            ccColor3B real = effectManager->activeColorForIndex((int)id);
            if (!activeColorChecked && (real.r != activeColor.r || real.g != activeColor.g || real.b != activeColor.b))
                activeColorMismatches++;
            activeColor = real;
        }

        if (activeColor.r != sprite->m_color.r || activeColor.g != sprite->m_color.g || activeColor.b != sprite->m_color.b) {
            if (colorDifferencesLogged.size() < 40 && colorDifferencesLogged.insert((int)id).second) {
                geode::log::info(
                    "[colors] channel {}: sprite color ({},{},{}), active color ({},{},{}), {}",
                    id, sprite->m_color.r, sprite->m_color.g, sprite->m_color.b,
                    activeColor.r, activeColor.g, activeColor.b, useActiveColors ? "drawing the active color" : "drawing the sprite color"
                );
            }

            if (useActiveColors) {
                channelColor.r = activeColor.r;
                channelColor.g = activeColor.g;
                channelColor.b = activeColor.b;
            }
        }
    }

    if (!activeColorChecked) {
        activeColorChecked = true;
        if (activeColorMismatches > 0) {
            activeColorDirect = false;
            geode::log::warn("[colors] reading the active color from the sprite differs from the game's function for {} channels, calling the function for every channel", activeColorMismatches);
        } else {
            geode::log::info("[colors] reading the active color from the sprite gives the same as the game's function");
        }
    }

    colorChannelBuffer->u_channelColors[COLOR_CHANNEL_BLACK] = { 0, 0, 0, 255 };

    // Which channels blend (additively) right now. The culling shader picks the draw pass of
    // every sprite from this, so it follows the color triggers while the level plays.
    memset(colorChannelBuffer->u_channelBlending, 0, sizeof(colorChannelBuffer->u_channelBlending));
    for (usize i = 0; i < colorChannelsIsBlending.size() && i < COLOR_CHANNEL_COUNT; i++) {
        if (colorChannelsIsBlending[i])
            colorChannelBuffer->u_channelBlending[i >> 5] |= 1u << (i & 31);
    }
    colorChannelBuffer->u_channelBlending[COLOR_CHANNEL_ALWAYS_BLENDING >> 5] |= 1u << (COLOR_CHANNEL_ALWAYS_BLENDING & 31);

    // Colors only change when a trigger runs or something pulses, most frames nothing did
    if (!lastUploadedColorChannels)
        lastUploadedColorChannels = makeUnique<ColorChannelBuffer>();

    if (!colorChannelsUploaded || memcmp(colorChannelBuffer.get(), lastUploadedColorChannels.get(), sizeof(ColorChannelBuffer)) != 0) {
        colorChannelBufferObject->write(colorChannelBuffer.get(), sizeof(ColorChannelBuffer));
        memcpy(lastUploadedColorChannels.get(), colorChannelBuffer.get(), sizeof(ColorChannelBuffer));
        colorChannelsUploaded = true;
    }    PROFILER_POP();
    timer.end();
}

static u32 convertToShaderHSV(const ccHSVValue& hsv) {
    u32 hue = hsv.h + 256.f;
    u32 sat = ( hsv.s + (hsv.absoluteSaturation ? 1.0 : 0.0) ) * 127.5f;
    u32 val = ( hsv.v + (hsv.absoluteBrightness ? 1.0 : 0.0) ) * 127.5f;

    u32 ret = (hue & HSV_HUE_MASK) << HSV_HUE_BIT |
              (sat & HSV_SAT_MASK) << HSV_SAT_BIT |
              (val & HSV_VAL_MASK) << HSV_VAL_BIT;

    if (hsv.absoluteSaturation) ret |= HSV_SAT_ADD;
    if (hsv.absoluteBrightness) ret |= HSV_VAL_ADD;
    return ret;
}

void Renderer::setupLighterColor() {
    /*
        GameObject::getActiveColorForMode(1012, ...) runs the color through GJEffectManager::colorForEffect
        with a hue of 0, a saturation that is multiplied, and a brightness that is added (the second flag of the
        HSV). The saturation and the brightness are two floats in the literal pool right behind the function,
        at 0x130 and 0x134 bytes from its start (DAT_0074a808 and DAT_0074a80c, the function is at 0074a6d8).
    */
    tintData->u_lighterHSV = 0;

    // GameObject::getActiveColorForMode(int, bool), the game's library exports it by this name
    auto function = (const u8*)dlsym(RTLD_DEFAULT, "_ZN10GameObject21getActiveColorForModeEib");
    if (!function) {
        geode::log::warn("[lighter] couldn't find GameObject::getActiveColorForMode, the Lighter channel keeps its own color");
        return;
    }

    float saturation, brightness;
    std::memcpy(&saturation, function + 0x130, sizeof(float));
    std::memcpy(&brightness, function + 0x134, sizeof(float));

    if (!std::isfinite(saturation) || !std::isfinite(brightness) || std::fabs(saturation) > 4.0f || std::fabs(brightness) > 4.0f) {
        geode::log::warn("[lighter] the values in the game's code look wrong (saturation {}, brightness {}), the Lighter channel keeps its own color", saturation, brightness);
        return;
    }

    ccHSVValue hsv;
    hsv.h = 0.0f;
    hsv.s = saturation;
    hsv.v = brightness;
    hsv.absoluteSaturation = false;
    hsv.absoluteBrightness = true;
    tintData->u_lighterHSV = convertToShaderHSV(hsv);

    geode::log::info("[lighter] the Lighter channel multiplies the saturation by {} and adds {} to the brightness (read from the game's code)", saturation, brightness);
}

bool Renderer::generateStaticRenderingBuffer(std::vector<GameObject*>& objects) {
    std::vector<ObjectInfo> objectInfos;
    objectInfos.resize(renderedGameObjectCount);

    usize index = 0;

    for (auto object : objects) {
        auto objectInfo = &objectInfos[index];

        objectInfo->startPosition = ccPointToGLM(object->m_startPosition);
        if (object->getHasRotateAction())
            objectInfo->rotationSpeed = ((EnhancedGameObject*)object)->m_rotationDelta; // 'rotationDelta' is incorrect naming
        else
            objectInfo->rotationSpeed = 0.0;

        objectInfo->flags = 0;
        if (object->m_usesAudioScale) {
            objectInfo->flags |= OBJECT_FLAG_USES_AUDIO_SCALE;
        
            if (object->m_customAudioScale) {
                objectInfo->flags |= OBJECT_FLAG_CUSTOM_AUDIO_SCALE;
                objectInfo->audioScaleMin = object->m_minAudioScale;
                objectInfo->audioScaleMax = object->m_maxAudioScale;
            }
            
            if (typeinfo_cast<RingObject*>(object))
                objectInfo->flags |= OBJECT_FLAG_IS_ORB;
        }

        objectInfo->baseColorChannelId = object->m_activeMainColorID;
        objectInfo->detailColorChannelId = object->m_activeDetailColorID;

        if (object->m_baseColor && object->m_baseColor->m_usesHSV) {
            objectInfo->flags |= OBJECT_FLAG_HAS_BASE_HSV;
            objectInfo->baseHSV = convertToShaderHSV(object->m_baseColor->m_hsv);
        }

        if (object->m_detailColor && object->m_detailColor->m_usesHSV) {
            objectInfo->flags |= OBJECT_FLAG_HAS_DETAIL_HSV;
            objectInfo->detailHSV = convertToShaderHSV(object->m_detailColor->m_hsv);
        }

        objectInfo->opacity = (object->m_opacityMod2 > 0.0) ? object->m_opacityMod2 : 1.0;
        objectInfo->glowOpacity = object->m_opacityMod;

        objectInfo->blackChildOpacity = 1.0f;
        if (object->m_hasCustomChild && !object->m_blackChildOpacityLocked && object->m_blackChildOpacity > 0.0f)
            objectInfo->blackChildOpacity = object->m_blackChildOpacity;

        // An object that can't color its glow draws the glow sprite with the color the game gave it
        if (object->m_cantColorGlow && object->m_glowSprite) {
            auto glowColor = object->m_glowSprite->getColor();
            objectInfo->flags |= OBJECT_FLAG_HAS_STATIC_GLOW_COLOR;
            objectInfo->staticGlowColor = (u32)glowColor.r | ((u32)glowColor.g << 8) | ((u32)glowColor.b << 16) | (255u << 24);
        }

        objectInfo->groupCombinationIndex = groupManager.getGroupCombinationIndexForObject(object);
        objectInfo->varianceIndex = (u32)std::max<i32>(0, (i32)object->m_varianceIndex);

        if (object->m_isInvisibleBlock) objectInfo->flags |= OBJECT_FLAG_IS_INVISIBLE_BLOCK;
        if (object->m_customGlowColor)  objectInfo->flags |= OBJECT_FLAG_SPECIAL_GLOW_COLOR;
        if (object->m_objectType == GameObjectType::Solid)
            objectInfo->flags |= OBJECT_FLAG_IS_STATIC_OBJECT;
        objectInfo->fadeMargin = object->m_fadeMargin;

        objectSRBIndicies[object] = index;
        index++;
    }

    srbBuffer = Buffer::createStaticDraw("Static rendering buffer", objectInfos.data(), objectInfos.size() * sizeof(ObjectInfo));
    return srbBuffer != nullptr;
}

static glm::vec2 linePoint = { 100, 200 };
static float     lineAngle = 0;

static ConvexPolygon polygon;

static isize triangleIndex = 0;

static void drawLine(Renderer* ren, const Line& line, const glm::vec4& color) {
    glm::vec2 npp = { line.normal.y, -line.normal.x };

    glm::vec2 p1 = line.firstPoint() + npp *  10000.f;
    glm::vec2 p2 = line.firstPoint() + npp * -10000.f;

    ren->drawLine(p1, p2, color);
}

static void drawCross(Renderer* ren, const glm::vec2& point, const glm::vec4& color) {
    ren->drawLine(point + glm::vec2(-5, -5), point + glm::vec2( 5,  5), color);
    ren->drawLine(point + glm::vec2(-5,  5), point + glm::vec2( 5, -5), color);
}

float CAMERA_CULL_RECT_SCALE = 1.3;

void Renderer::draw() {
    PROFILER_PUSH("Renderer::draw");

    const bool perf = bismuth::debugTools;
    double perfStart = 0.0, perfFetchEnd = 0.0, perfPrepEnd = 0.0, perfPredrawStart = 0.0, perfPredrawEnd = 0.0;
    if (perf) {
        perfStart = perfNow();
        perfBeginFrame(perfStart);
    }
    
    if (debugTextEnabled) {
        glBeginQuery(GL_TIME_ELAPSED, timeElapsedQuery);
    }

    // Two GPU timers for the [perf] line, they can't run together with the one of the debug text
    const bool gpuTimers = perf && !debugTextEnabled;
    if (gpuTimers)
        perfGpuCollect();

    fetchBlendingStates();
    if (perf)
        perfFetchEnd = perfNow();

    #ifdef GEODE_ANDROID
    // Every 2 seconds of level time the culling shader counts what happens to the sprites
    i64 bucket = (i64)(gameTimer / 2.0);
    collectDiagnostics = bismuth::debugTools && !keepOptimizationsInDebug && bucket != diagnosticsBucket;
    diagnosticsBucket = bucket;
    #endif

    storeGLStates();
    prepareShaderUniforms();
    if (!isPaused()) {
        prepareColorChannelBuffer();

        // Pulses on groups: the entries go behind the channels in the color channel buffer, the group
        // combinations that have them get their pulseIndex (written by prepareGroupStateBuffer)
        if (groupManager.updatePulseEntries(layer->m_effectManager)) {
            auto& pulseWords = groupManager.getPulseWords();
            if (!pulseWords.empty())
                colorChannelBufferObject->write(pulseWords.data(), pulseWords.size() * sizeof(u32), sizeof(ColorChannelBuffer));
        }

        // auto timer = BProfiler::start("Generate group state buffer");
        groupManager.prepareGroupStateBuffer();
        // timer.end();
        if (perf)
            perfPrepEnd = perfNow();

        // glm::vec2 bl = view.bottomLeft;
        // glm::vec2 br = view.bottomLeft + view.rightVector;
        // glm::vec2 tl = view.bottomLeft + view.upVector;
        // glm::vec2 tr = view.bottomLeft + view.rightVector + view.upVector;

        // drawLine(bl, br, glm::vec4(1, 1, 0, 1));
        // drawLine(br, tr, glm::vec4(1, 1, 0, 1));
        // drawLine(tr, tl, glm::vec4(1, 1, 0, 1));
        // drawLine(tl, bl, glm::vec4(1, 1, 0, 1));

        #ifdef GEODE_ANDROID
        if (collectDiagnostics)
            objectBatch.resetDiagnostics();
        #endif

        if (perf)
            perfPredrawStart = perfNow();
        if (gpuTimers)
            perfGpuBegin(0);
        objectBatch.predraw();
        if (gpuTimers)
            perfGpuEnd(0);
        if (perf)
            perfPredrawEnd = perfNow();

        #ifdef GEODE_ANDROID
        if (collectDiagnostics)
            logDiagnostics();
        #endif
    }

    // The uniform buffer, draw commands and raw sprites texture that all layers use. Once per frame
    // here, not once per layer.
    objectBatch.bindDrawBuffers();

    // Runs until finish(), which is where the layers are done
    if (gpuTimers)
        perfGpuBegin(1);

    renderingTimer.start();

    /*
    glm::vec2 normal { glm::cos(glm::radians(lineAngle)), glm::sin(glm::radians(lineAngle)) };

    drawLine(linePoint, linePoint + normal * 10.f, glm::vec4(0, 1, 0, 1));

    Line line { linePoint, normal };

    ::drawLine(this, line, glm::vec4(1, 0, 0, 1));

    for (const auto& mline : polygon.getLines()) {
        ::drawLine(this, mline, glm::vec4(0.5, 0.5, 0.5, 1));
    
        auto inter = line.intersectionWith(mline);
        if (inter)
            drawCross(this, inter.value(), glm::vec4(0, 0, 1, 1));
    }

    std::vector<glm::vec2> verticies;

    polygon.triangulate([&](const auto& p1, const auto& p2, const auto& p3) {
        verticies.push_back(p1);
        verticies.push_back(p2);
        verticies.push_back(p3);
    });

    if (triangleIndex >= (verticies.size() / 3))
        triangleIndex = 0;

    if (verticies.size() != 0) {
        auto p1 = verticies[triangleIndex * 3 + 0];
        auto p2 = verticies[triangleIndex * 3 + 1];
        auto p3 = verticies[triangleIndex * 3 + 2];

        drawLine(p1, p2, glm::vec4(0, 1, 0, 1));
        drawLine(p2, p3, glm::vec4(0, 1, 0, 1));
        drawLine(p3, p1, glm::vec4(0, 1, 0, 1));
    }
    */

    restoreGLStates();

    if (perf) {
        double perfEnd = perfNow();
        double prepMs    = perfPrepEnd > 0.0 ? perfPrepEnd - perfFetchEnd : 0.0;
        double predrawMs = perfPredrawEnd > 0.0 ? perfPredrawEnd - perfPredrawStart : 0.0;
        perfEndFrame(perfFetchEnd - perfStart, prepMs, predrawMs, perfEnd - perfStart);
    }

    PROFILER_POP();
}

double Renderer::perfNow() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void Renderer::perfBeginFrame(double now) {
    if (perfLastStart > 0.0) {
        double interval = now - perfLastStart;
        if (interval < 1000.0 && !isPaused())
            perfFrameMs.push_back((float)interval);

        // The layer draws of the previous frame ran after its draw() returned
        perfSum[4] += perfNodeFrameMs;
        perfMax[4] = std::max(perfMax[4], perfNodeFrameMs);
    }
    perfNodeFrameMs = 0.0;
    perfLastStart = now;

    if (perfWindowStart == 0.0)
        perfWindowStart = now;

    if (now - perfWindowStart >= 2000.0) {
        perfLog(now - perfWindowStart);
        perfFrameMs.clear();
        for (int i = 0; i < 5; i++) {
            perfSum[i] = 0.0;
            perfMax[i] = 0.0;
        }
        perfCount = 0;
        perfNodeDraws = 0;
        perfUpdateSum = perfUpdateMax = 0.0;
        perfLoopSum = perfLoopMax = 0.0;
        perfUpdateCount = perfLoopCount = 0;
        for (int i = 0; i < 8; i++) perfHookSum[i] = 0.0;
        for (int k = 0; k < 2; k++) {
            perfGpuSum[k] = 0.0;
            perfGpuMax[k] = 0.0;
            perfGpuCount[k] = 0;
        }
        perfWindowStart = now;
    }
}

void Renderer::perfGpuBegin(int kind) {
    u32 slot = (u32)(perfGpuFrame % 3);
    glBeginQuery(GL_TIME_ELAPSED, perfGpuQuery[kind][slot]);
    perfGpuIssued[kind][slot] = true;
    perfGpuActive[kind] = true;
}

void Renderer::perfGpuEnd(int kind) {
    glEndQuery(GL_TIME_ELAPSED);
    perfGpuActive[kind] = false;
}

void Renderer::perfGpuCollect() {
    // A query that is still running (a frame that never got to finish) is ended first
    for (int kind = 0; kind < 2; kind++) {
        if (perfGpuActive[kind])
            perfGpuEnd(kind);
    }

    perfGpuFrame++;
    u32 slot = (u32)(perfGpuFrame % 3);

    // The slot was used 3 frames ago, its result is there by now. If it isn't, skip it instead of waiting.
    for (int kind = 0; kind < 2; kind++) {
        if (!perfGpuIssued[kind][slot])
            continue;
        perfGpuIssued[kind][slot] = false;

        GLuint available = 0;
        glGetQueryObjectuiv(perfGpuQuery[kind][slot], GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available)
            continue;

        int64_t nanoseconds = 0;
        glGetQueryObjecti64v(perfGpuQuery[kind][slot], GL_QUERY_RESULT, &nanoseconds);

        double ms = (double)nanoseconds / 1000000.0;
        perfGpuSum[kind] += ms;
        perfGpuMax[kind] = std::max(perfGpuMax[kind], ms);
        perfGpuCount[kind]++;
    }
}

void Renderer::perfEndFrame(double fetchMs, double prepMs, double predrawMs, double totalMs) {
    double values[4] = { totalMs, fetchMs, prepMs, predrawMs };
    for (int i = 0; i < 4; i++) {
        perfSum[i] += values[i];
        perfMax[i] = std::max(perfMax[i], values[i]);
    }
    perfCount++;
}

void Renderer::perfLog(double windowMs) {
    usize n = perfFrameMs.size();
    if (n < 5 || perfCount == 0)
        return;

    std::vector<float> sorted = perfFrameMs;
    std::sort(sorted.begin(), sorted.end());

    double sum = 0.0;
    for (float v : sorted) sum += v;
    double avg = sum / (double)n;

    double variance = 0.0;
    for (float v : sorted) variance += (v - avg) * (v - avg);
    double sd = std::sqrt(variance / (double)n);

    auto pct = [&](double p) { return (double)sorted[std::min(n - 1, (usize)(p * (double)n))]; };
    double c = (double)perfCount;

    blog::info(
        "[perf] {} frames, {:.1f} fps | frame ms: avg {:.2f} p50 {:.2f} p95 {:.2f} p99 {:.2f} max {:.2f} sd {:.2f} | cpu ms avg(max): draw {:.2f}({:.2f}) fetch {:.2f}({:.2f}) prep {:.2f}({:.2f}) predraw {:.2f}({:.2f}) layers {:.2f}({:.2f}) in {:.0f} draws/frame | game update {:.2f}({:.2f}) | per frame inside update: visibility {:.2f} move {:.2f} rotation {:.2f} transform {:.2f} renderer.update {:.2f} | inside visibility: colors {:.2f} particles {:.2f} | gpu ms avg(max): culling {:.2f}({:.2f}) layers {:.2f}({:.2f})",
        n, (double)n * 1000.0 / windowMs,
        avg, pct(0.5), pct(0.95), pct(0.99), (double)sorted.back(), sd,
        perfSum[0] / c, perfMax[0], perfSum[1] / c, perfMax[1], perfSum[2] / c, perfMax[2],
        perfSum[3] / c, perfMax[3], perfSum[4] / c, perfMax[4],
        (double)perfNodeDraws / c,
        perfUpdateCount ? perfUpdateSum / (double)perfUpdateCount : 0.0, perfUpdateMax,
        perfHookSum[0] / (double)n, perfHookSum[1] / (double)n, perfHookSum[2] / (double)n, perfHookSum[3] / (double)n, perfHookSum[4] / (double)n,
        perfHookSum[5] / (double)n, perfHookSum[6] / (double)n,
        perfGpuCount[0] ? perfGpuSum[0] / (double)perfGpuCount[0] : 0.0, perfGpuMax[0],
        perfGpuCount[1] ? perfGpuSum[1] / (double)perfGpuCount[1] : 0.0, perfGpuMax[1]
    );
}

void Renderer::finish() {
    renderingTimer.stop();

    if (perfGpuActive[1])
        perfGpuEnd(1);

    if (debugTextEnabled) {
        renderTime = 0;
        glEndQuery(GL_TIME_ELAPSED);
        glGetQueryObjecti64v(timeElapsedQuery, GL_QUERY_RESULT, &renderTime);
    }

    if (debugText && debugText->isVisible())
        updateDebugText();
}

void Renderer::updateDebugText() {
    if (!debugText)
        return;

    std::string text = "";

    text += overdrawView.getDebugText();

    if (!enabled) {
        text += "Bismuth renderer is disabled\n";
        text += "Press F8 to enable\n";
    } else {
        if (debugTextEnabled) {
            auto screenSize = CCDirector::get()->getWinSizeInPixels();

            text += fmt::format("Bismuth renderer {}\n", Mod::get()->getVersion().toVString());
            text += fmt::format("OpenGL {}\n", (const char*)glGetString(GL_VERSION));
            text += fmt::format("{}\n", (const char*)glGetString(GL_RENDERER));
            text += fmt::format("Window: {}x{}\n", screenSize.width, screenSize.height);
            text += fmt::format("GPU time: {}ms\n", (double)renderTime / 1000000.0);
            text += fmt::format("Vertex buffer size: {}\n", byteSizeToString(objectBatch.getVertexBufferSize()));
            text += fmt::format("Sprites on screen: {}\n", spritesOnScreen);
            text += fmt::format("Static rendering buffer size: {}\n", byteSizeToString(srbBuffer->getSize()));
            text += fmt::format("Group state buffer size: {}\n", byteSizeToString(groupManager.getGroupStateBufferSize()));
            text += fmt::format("Color channel buffer size: {}\n", byteSizeToString(sizeof(ColorChannelBuffer)));
            text += "\n";
            text += BProfiler::toString();
            text += "\n";
            text += "Press F3 to hide this screen\n";
        } else if (differenceModeEnabled)
            text += "_\n";
    }

    if (text == lastDebugText)
        return;

    lastDebugText = std::move(text);
    debugText->setString(lastDebugText.c_str());
    debugTextOutline1->setString(lastDebugText.c_str());
    debugTextOutline2->setString(lastDebugText.c_str());
}

void Renderer::bindCullingComputeShaderBuffers() {
    gameStateBuffer->bindAsUniformBuffer(GAME_STATE_BUFFER_BINDING);
    srbBuffer->bindAsStorageBuffer(OBJECT_INFO_BUFFER_BINDING);
    colorChannelBufferObject->bindAsStorageBuffer(COLOR_CHANNEL_BUFFER_BINDING);
    tintBufferObject->bindAsUniformBuffer(TINT_BUFFER_BINDING);
    groupManager.bindGroupStateBuffer();
}

void Renderer::fetchBlendingStates() {
    for (int i = 0; i < colorChannelsIsBlending.size(); i++) {
        auto vec = layer->m_effectManager->m_colorActionVector[i];
        if (vec)
            colorChannelsIsBlending[i] = vec->m_blending;
    }

    colorChannelsIsBlending[COLOR_CHANNEL_P1]  = true;
    colorChannelsIsBlending[COLOR_CHANNEL_P2]  = true;
    colorChannelsIsBlending[COLOR_CHANNEL_LBG] = true;
}

Shader* Renderer::prepareDraw() {
    PROFILER_PUSH("Renderer::prepareDraw");
    storeGLStates();
    shader->use();
    PROFILER_POP();
    return shader;
}

void Renderer::finishDraw() {
    restoreGLStates();
}

void Renderer::update(float dt) {
    gameTimer += dt;

    // The debug text is refreshed in finish(), once per drawn frame.
    // The audio scale that used to be calculated here was never used,
    // but it still made a call into FMOD every update.

    adoptNewRuntimeObjects();

    auto& gstate = layer->m_gameState;
    cameraCenterPos = ccPointToGLM(gstate.m_cameraPosition2 + CCPoint(layer->m_cameraWidth * 0.5, layer->m_cameraHeight * 0.5));
}

CCSpriteBatchNode* Renderer::getSpriteBatchNodeWithLayerId(LayerKey id) {
    CCNode* node = layer->parentForZLayer((i32)id.zlayer, id.blending, (i32)id.spriteSheet, false);
    
    if (!node || layer->m_batchNodes->indexOfObject(node) == UINT_MAX)
        return nullptr;

    return (CCSpriteBatchNode*)node;
}

Ref<Renderer> Renderer::create(PlayLayer* layer, CCArray* objects) {
    auto ren = new Renderer;

    if (ren->init(layer, objects)) {
        ren->autorelease();
        return ren;
    }
    
    delete ren;
    return nullptr;
}

Renderer* Renderer::get() {
    return currentRenderer;
}

bool Renderer::useOptimizations() {
    if (canEnableDisableIngame() && !keepOptimizationsInDebug)
        return false;

    return true;
}

void Renderer::setEnabled(bool enabled) {
    this->enabled = enabled;
    this->setVisible(enabled);
    for (auto node : batchNodes)
        node->setVisible(enabled);
    for (auto batch : CCArrayExt<CCNode*>(layer->m_batchNodes))
        batch->setVisible(!enabled);
    updateDebugText();
}

void Renderer::reset() {
    groupManager.resetGroupStates();
    particleGroupsChanged = true;
}

void Renderer::updateDisabledParticles() {
    if (!hideDisabledParticles || particleObjects.empty())
        return;
    if (!particleGroupsChanged && particlesHiddenByUs.empty())
        return;

    // Same as the game's preUpdateVisibility: an object whose group is turned off gets deactivated
    if (particleGroupsChanged) {
        particleGroupsChanged = false;

        usize hidden = 0;
        for (auto particle : particleObjects) {
            if (particle->m_isGroupDisabled && particle->m_isActivated) {
                particle->deactivateObject(true);
                particlesHiddenByUs.insert(particle);
                hidden++;
            }
        }

        if (hidden > 0)
            geode::log::info("[particles] deactivated {} particle objects whose group is turned off", hidden);
    }

    if (particlesHiddenByUs.empty())
        return;

    // The ones whose group is on again are activated once they are near the camera, which the game's
    // loop over its active objects does for them
    CCSize winSize = CCDirector::sharedDirector()->getWinSize();
    float zoom = std::max(layer->m_gameState.m_cameraZoom, 0.01f);
    float width = winSize.width / zoom;
    float height = winSize.height / zoom;
    CCPoint camera = layer->m_gameState.m_cameraPosition;

    for (auto it = particlesHiddenByUs.begin(); it != particlesHiddenByUs.end();) {
        ParticleGameObject* particle = *it;
        if (particle->m_isGroupDisabled) {
            ++it;
            continue;
        }

        CCPoint position = particle->m_startPosition;
        bool isNear = position.x > camera.x - width && position.x < camera.x + width * 2.0f &&
                    position.y > camera.y - height && position.y < camera.y + height * 2.0f;
        if (!isNear) {
            ++it;
            continue;
        }

        particle->activateObject();
        it = particlesHiddenByUs.erase(it);
    }
}

void Renderer::snapshotGroupStates(const void* checkpoint, cocos2d::CCArray* liveCheckpoints) {
    // Forget the checkpoints that are gone, long practice runs make a lot of them
    std::set<const void*> live;
    live.insert(checkpoint);
    if (liveCheckpoints) {
        for (auto object : CCArrayExt<CCObject*>(liveCheckpoints))
            live.insert(object);
    }

    for (auto it = checkpointGroupStates.begin(); it != checkpointGroupStates.end();) {
        if (live.count(it->first))
            ++it;
        else
            it = checkpointGroupStates.erase(it);
    }

    checkpointGroupStates[checkpoint] = groupManager.takeSnapshot();
}

void Renderer::restoreGroupStates(const void* checkpoint) {
    auto it = checkpointGroupStates.find(checkpoint);
    if (it != checkpointGroupStates.end())
        groupManager.restoreSnapshot(it->second);
}

void Renderer::drawLine(const glm::vec2& p1, const glm::vec2& p2, const glm::vec4& color) {
    if (!basicShader)
        basicShader = Shader::create("basic.vert", "basic.frag");
    if (!basicShader)
        return;

    glm::vec2 data[2] = { p1, p2 };
    Buffer* buffer = Buffer::createStaticDraw("Line buffer", &data, sizeof(data));
    if (!buffer) return;
    buffer->bindAs(GL_ARRAY_BUFFER);

    u32 vao;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), 0);
    glEnableVertexAttribArray(0);

    kmMat4 matrixP;
	kmMat4 matrixMV;
	kmMat4 matrixMVP;
	kmGLGetMatrix(KM_GL_PROJECTION, &matrixP);
	kmGLGetMatrix(KM_GL_MODELVIEW, &matrixMV);
	kmMat4Multiply(&matrixMVP, &matrixP, &matrixMV);

    basicShader->use();
    basicShader->setMatrix4("u_mvp", matrixMVP.mat);
    basicShader->setVec4("u_color", color);

    glDrawArrays(GL_LINES, 0, 2);

    glDeleteVertexArrays(1, &vao);
    Buffer::destroy(buffer);
}

DECLARE_HOTKEY(KEY_F3, {
    if (currentRenderer)
        currentRenderer->toggleDebugText();
})

// Turning the renderer off in a session that wasn't set up for it (see Renderer::useOptimizations)
// leaves the vanilla renderer with objects that are no longer updated. So F8 and F9 only work
// when the "Enable debug tools" setting is on.
DECLARE_HOTKEY_IF(KEY_F8, debugToolsEnabled(), {
    if (currentRenderer)
        currentRenderer->setEnabled(!currentRenderer->isEnabled());
})

DECLARE_HOTKEY_IF(KEY_F9, debugToolsEnabled(), {
    if (currentRenderer)
        currentRenderer->setDifferenceModeEnabled(!currentRenderer->isDifferenceModeEnabled());
})

DECLARE_HOTKEY(KEY_F6, {
    BProfiler::useAverages(!BProfiler::isUsingAverages()); 
});

static i32 storedVAO, storedVBO, storedIBO, storedProgram;
static i32 storedBlendSrcAlpha, storedBlendSrcRGB;
static i32 storedBlendDstAlpha, storedBlendDstRGB;

static i32 storedTextures[9];

void storeGLStates() {
    PROFILER_PUSH("storeGLStates");
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &storedVAO);
    // glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &storedVBO);
    // glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &storedIBO);
    glGetIntegerv(GL_CURRENT_PROGRAM, &storedProgram);
    
    #ifdef GEODE_ANDROID
    // The batch nodes change the blend function. The engine remembers the last one it set and
    // skips setting it again when it is the same, so whatever is left behind would stay and the
    // nodes drawn after the objects (player, interface) would be blended wrong.
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &storedBlendSrcAlpha);
    glGetIntegerv(GL_BLEND_SRC_RGB,   &storedBlendSrcRGB);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &storedBlendDstAlpha);
    glGetIntegerv(GL_BLEND_DST_RGB,   &storedBlendDstRGB);
    #endif

    /*
    for (int i = 0; i < 9; i++) {
    }
    glActiveTexture(GL_TEXTURE0);
    */
    glGetIntegerv(GL_TEXTURE_BINDING_2D, storedTextures);
    glActiveTexture(GL_TEXTURE0);
    PROFILER_POP();
}

void restoreGLStates() {
    PROFILER_PUSH("restoreGLStates");
    glBindVertexArray(storedVAO);
    // glBindBuffer(GL_ARRAY_BUFFER, storedVBO);
    // glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, storedIBO);
    glUseProgram(storedProgram);

    #ifdef GEODE_ANDROID
    glBlendFuncSeparate(
        storedBlendSrcRGB,
        storedBlendDstRGB,
        storedBlendSrcAlpha,
        storedBlendDstAlpha
    );
    #endif

    /*
    for (int i = 0; i < 9; i++) {
    }
    glActiveTexture(GL_TEXTURE0);
    glActiveTexture(GL_TEXTURE0);
    */
    glBindTexture(GL_TEXTURE_2D, *storedTextures);
    PROFILER_POP();
}

//// AREA TINT ////

// Reads a field of a game object by its offset. The offsets come from the decompiled
// GJBaseGameLayer::processAreaTintGroupAction and processAreaEffects.
template <typename T>
static T tintRead(const void* base, usize offset) {
    T value;
    std::memcpy(&value, (const char*)base + offset, sizeof(T));
    return value;
}

void Renderer::tintWarnOnce(int id, const std::string& message) {
    if (tintWarnings.insert(id).second)
        geode::log::warn("[tint] {}", message);
}

void Renderer::checkTintLayout(EnterEffectInstance* instance) {
    // Only informative, the capture reads everything by the offsets from the decompile
    auto offsetOf = [&](const void* member) { return (usize)((const char*)member - (const char*)instance); };
    auto* effect = instance->m_gameObject;

    bool instanceOk =
        offsetOf(&instance->m_length) == 0x30 && offsetOf(&instance->m_lengthVariance) == 0x34 &&
        offsetOf(&instance->m_offsetVariance) == 0x3c && offsetOf(&instance->m_offsetYVariance) == 0x44 &&
        offsetOf(&instance->m_modFront) == 0x48 && offsetOf(&instance->m_modBack) == 0x4c &&
        offsetOf(&instance->m_deadzone) == 0x50 && offsetOf(&instance->m_tint) == 0x90 &&
        offsetOf(&instance->m_gameObject) == 0xc0 && offsetOf(&instance->m_targetID) == 0xcc &&
        offsetOf(&instance->m_centerID) == 0xd0 && offsetOf(&instance->m_paused) == 0xdc &&
        offsetOf(&instance->m_targetGroupIndex) == 0xe0;

    bool effectOk = false;
    if (effect) {
        auto effectOffset = [&](const void* member) { return (usize)((const char*)member - (const char*)effect); };
        effectOk =
            effectOffset(&effect->m_tintChannelID) == 0x794 && effectOffset(&effect->m_directionType) == 0x79c &&
            effectOffset(&effect->m_inbound) == 0x7c8 && effectOffset(&effect->m_hsvEnabled) == 0x7c9;
    }

    geode::log::info(
        "[tint] first area tint instance: Geode's field names match the offsets in the game's code: instance {}, trigger {}",
        instanceOk ? "yes" : "NO", effectOk ? "yes" : "NO"
    );

    auto offsetOfLayer = (usize)((const char*)&layer->m_varianceValues - (const char*)layer);
    geode::log::info("[tint] variance table offset in the layer: 0x{:x} (the game's code uses 0x1124)", offsetOfLayer);
}

void Renderer::logTintSelfTest() {
    // The shader mixes the colors linearly, like GameToolbox::multipliedColorValue(tint, color, factor)
    // looks to do by its argument names. This runs the real function so the log shows if that is so.
    auto test = [](ccColor3B minColor, ccColor3B maxColor, float factor) {
        ccColor3B result = GameToolbox::multipliedColorValue(minColor, maxColor, factor);
        auto linear = [&](u8 a, u8 b) { return (int)(a + (b - a) * factor); };
        geode::log::info(
            "[tint] multipliedColorValue(({},{},{}), ({},{},{}), {}) = ({},{},{}), a linear mix gives about ({},{},{})",
            minColor.r, minColor.g, minColor.b, maxColor.r, maxColor.g, maxColor.b, factor,
            result.r, result.g, result.b,
            linear(minColor.r, maxColor.r), linear(minColor.g, maxColor.g), linear(minColor.b, maxColor.b)
        );
    };
    test(ccc3(255, 0, 0), ccc3(0, 0, 255), 0.25f);
    test(ccc3(200, 100, 50), ccc3(0, 50, 250), 0.8f);
}

bool Renderer::captureTintInstance(EnterEffectInstance* instance, const CCPoint& position, bool targetGroups) {
    if (!getTintOnGPU() || !tintData || !instance)
        return false;

    if (tintWarnings.insert(-1).second)
        checkTintLayout(instance);

    // Offsets in EnterEffectInstance: 0x30 length, 0x34 length variance, 0x3c offset variance,
    // 0x44 offset Y variance, 0x48 mod front, 0x4c mod back, 0x50 deadzone, 0x90 tint, 0xc0 trigger object,
    // 0xcc target group, 0xd0 center group, 0xe0 target group index
    auto* effect = tintRead<void*>(instance, 0xc0);
    if (!effect)
        return false;

    // This is the pass for objects that get their effect from a parent group, not drawn yet
    if (targetGroups || tintRead<i32>(instance, 0xe0) > 0) {
        tintWarnOnce(1, "an area tint trigger uses a target group index (linked group), that is not drawn on the GPU");
        return false;
    }

    // Offsets in EnterEffectObject: 0x794 tint channel, 0x79c mode, 0x7c8 inbound (reversed),
    // 0x7c9 HSV enabled, 0x651 / 0x652 don't tint detail / base, 0x5f4 center override
    if (tintRead<u8>(effect, 0x7c9) != 0) {
        tintWarnOnce(2, "an area tint trigger uses HSV, that is not drawn on the GPU yet");
        return false;
    }

    float tintAmount = tintRead<float>(instance, 0x90);
    if (tintAmount == 0.0f)
        return true; // mixes nothing

    i32 slot = groupManager.getTintSlot(tintRead<i32>(instance, 0xcc));
    if (slot == GroupManager::TINT_SLOT_NO_OBJECTS)
        return true; // no object to tint
    if (slot < 0) {
        tintWarnOnce(3, "area tint and area fade target a 65th different group, only 64 are drawn on the GPU");
        return false;
    }

    if (tintFrameCount >= TINT_MAX_INSTANCES) {
        tintWarnOnce(4, "more than 32 area tint instances are active at once, the rest is not drawn on the GPU");
        return false;
    }

    glm::vec2 center = getAreaEffectCenter(instance, effect, position);

    ccColor3B tintColor = layer->m_effectManager->activeColorForIndex(tintRead<i32>(effect, 0x794));

    u32 flags = 0;
    if (tintRead<u8>(effect, 0x7c8) != 0) flags |= 1; // reversed
    if (tintRead<u8>(effect, 0x652) == 0) flags |= 2; // tints the base color
    if (tintRead<u8>(effect, 0x651) == 0) flags |= 4; // tints the detail color

    i32 mode = tintRead<i32>(effect, 0x79c);
    if (mode != 1 && mode != 2)
        mode = 0;

    glm::vec4* data = &tintData->u_tintData[tintFrameCount * 4];
    data[0] = glm::vec4(center.x, center.y, tintRead<float>(instance, 0x30), tintRead<float>(instance, 0x34));
    data[1] = glm::vec4(
        tintRead<float>(instance, 0x3c), tintRead<float>(instance, 0x44),
        tintRead<float>(instance, 0x48), tintRead<float>(instance, 0x4c)
    );
    data[2] = glm::vec4(tintRead<float>(instance, 0x50), tintAmount, tintColor.r / 255.0f, tintColor.g / 255.0f);
    data[3] = glm::vec4(tintColor.b / 255.0f, (float)slot, (float)mode, (float)flags);

    tintFrameCount++;
    return true;
}

glm::vec2 Renderer::getAreaEffectCenter(EnterEffectInstance* instance, void* effect, const CCPoint& position) {
    // The center the game worked out already has the trigger's offset in it. When the center is an
    // object, the game used the position of the object on the CPU, which doesn't follow the move and
    // rotate triggers that run on the GPU. Replace that part with where the object is drawn.
    glm::vec2 center = ccPointToGLM(position);

    i32 centerId = tintRead<i32>(effect, 0x5f4);
    if (centerId == 0)
        centerId = tintRead<i32>(instance, 0xd0);

    if (centerId > 0) {
        GameObject* centerObject = layer->tryGetMainObject(centerId);
        if (centerObject)
            center += groupManager.getObjectPosition(centerObject) - ccPointToGLM(centerObject->getRealPosition());
    }

    return center;
}

bool Renderer::captureFadeInstance(EnterEffectInstance* instance, const CCPoint& position, bool targetGroups) {
    if (!getFadeOnGPU() || !tintData || !instance)
        return false;

    // Instance offsets are the same as for tint, 0x98 is the "to" opacity and 0x9c the "from" opacity
    auto* effect = tintRead<void*>(instance, 0xc0);
    if (!effect)
        return false;

    if (targetGroups || tintRead<i32>(instance, 0xe0) > 0) {
        tintWarnOnce(11, "an area fade trigger uses a target group index (linked group), that is not drawn on the GPU");
        return false;
    }

    i32 slot = groupManager.getTintSlot(tintRead<i32>(instance, 0xcc));
    if (slot == GroupManager::TINT_SLOT_NO_OBJECTS)
        return true; // no object to fade
    if (slot < 0) {
        tintWarnOnce(3, "area tint and area fade target a 65th different group, only 64 are drawn on the GPU");
        return false;
    }

    if (fadeFrameCount >= FADE_MAX_INSTANCES) {
        tintWarnOnce(12, "more than 48 area fade instances are active at once, the rest is not drawn on the GPU");
        return false;
    }

    glm::vec2 center = getAreaEffectCenter(instance, effect, position);

    i32 mode = tintRead<i32>(effect, 0x79c);
    if (mode != 1 && mode != 2)
        mode = 0;

    float reversed = tintRead<u8>(effect, 0x7c8) != 0 ? 1.0f : 0.0f;

    glm::vec4* data = &tintData->u_fadeData[fadeFrameCount * 4];
    data[0] = glm::vec4(center.x, center.y, tintRead<float>(instance, 0x30), tintRead<float>(instance, 0x34));
    data[1] = glm::vec4(
        tintRead<float>(instance, 0x3c), tintRead<float>(instance, 0x44),
        tintRead<float>(instance, 0x48), tintRead<float>(instance, 0x4c)
    );
    data[2] = glm::vec4(tintRead<float>(instance, 0x50), tintRead<float>(instance, 0x9c), tintRead<float>(instance, 0x98), (float)slot);
    data[3] = glm::vec4((float)mode, reversed, 0.0f, 0.0f);

    fadeFrameCount++;
    return true;
}
