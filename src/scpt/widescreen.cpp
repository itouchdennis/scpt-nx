// The picture's shape. The campaign draws for a 4:3 television, 640 x 480, whatever the console says: widescreen here
// is the port's own (app.h: Shape).
//
// The world: the camera's scene node makes its projection from the view angle, across, and one constant, the picture's
// shape (width over height; the game's 1.2121 is a television's for 640 pixels). The shape set to the frame's own and
// the angle widened so that the height seen stays the game's, everything after it (culling, projecting a place onto
// the screen) follows by itself.
//
// The HUD: every tile and letter is an FCanvasUtil::DrawTile in 640 x 480. In a wide frame each is made narrower by
// what the frame stretches it, towards the side its element belongs to: the script function that draws it tells which
// one that is. What touches an edge of the screen (the masks of the scopes and the binoculars) goes on to the frame's.
//
// A frame without the world, or with a movie or a menu that fills the screen, is a 4:3 picture: a movie is shown as
// one, the others as the player likes (Settings::menus_stretched).
#include <cmath>
#include <cstring>
#include <string_view>
#include <unordered_map>

#include "app/app.h"
#include "gpu/backend.h"
#include "scpt/scpt.h"
#include "scpt/unreal.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {

constexpr uint32_t kShapeConstant = 0x43D74C;  // float, read by the node's matrix update alone
constexpr float kGameShape = 1.21212f;
constexpr uint32_t kNodeViewport = 0x4, kNodeFov = 0x214;    // FCameraSceneNode: degrees across
constexpr uint32_t kViewportWidth = 0x80;                    // the viewport's size in pixels, whole numbers
// the loading screen's fades: where they present, and their quads (x y z w and two times u v), on the stack but one
constexpr uint32_t kFadeInSwap = 0x23D72, kFadeQuad = 0x68;
constexpr uint32_t kFadeOutSwap = 0x2394F, kPictureQuad = 0x42BA18, kTextQuad = 0xB8;
constexpr uint32_t kFadeVertex = 0x20, kFadeU = 0x10, kFadeU2 = 0x18;
constexpr uint32_t kTextureStates = 0x348A40, kStageStates = 0x80;  // D3D__TextureState, a stage of it; first ADDRESSU
constexpr uint32_t kWrapClamp = 3, kWrapBorder = 4;
constexpr float kHalfRadians = 3.14159265f / 360.0f;

bool g_world = false;   // this frame has drawn the world
bool g_menu = false;    // over it a menu that fills the screen
bool g_movie = false;   // or a movie that does, which is 4:3 in every shape
bool g_player = false;  // the full screen player runs, with a loop of its own

bool Reshaped() { return app::Get().shape != app::Shape::Stretched; }
bool Wide() { return app::Get().shape == app::Shape::Wide && app::Widescreen(); }

float WidenedTan(float half) { return std::tan(half) * app::Aspect() / kGameShape; }

// the script functions running, the innermost first
struct Running {
    uint32_t function;  // UFunction
    Running* caller;
};
Running* g_running = nullptr;

// the x that stays where it is when an element is made narrower
enum class Anchor : uint8_t { None, Left, Centre, Right };

Anchor FunctionAnchor(uint32_t function) {
    static std::unordered_map<uint32_t, Anchor> known;  // (by name: a level's functions go with it)
    // its class; a state's function belongs to the state, that to the class
    uint32_t owner = R32(function + ue::kOuter), outer = R32(owner + ue::kOuter);
    if (outer && ue::ObjectClass(outer) == ue::ObjectClass(ue::ObjectClass(outer))) owner = outer;
    uint32_t key = ue::ObjectName(function) * 31 + ue::ObjectName(owner);
    if (auto it = known.find(key); it != known.end()) return it->second;
    std::string_view name = ue::NameText(ue::ObjectName(function)), type = ue::NameText(ue::ObjectName(owner));
    auto has = [&](std::string_view part) { return name.find(part) != std::string_view::npos; };
    Anchor a = Anchor::None;
    if (type == "ECommunicationBox" || type == "ETimer") a = Anchor::Left;
    // the item in hand with the goal beside it, the quick inventory, the stealth meter
    else if (type == "EQInvHUD") a = Anchor::Right;
    else if (type == "EchelonMainHUD" && (has("LifeBar") || has("Alarm") || has("Jauge"))) a = Anchor::Right;
    known.emplace(key, a);
    return a;
}

// that of the element being drawn: helpers (StandardDisplay's text) are their caller's
Anchor ElementAnchor() {
    for (const Running* r = g_running; r; r = r->caller)
        if (Anchor a = FunctionAnchor(r->function); a != Anchor::None) return a;
    return Anchor::Centre;
}

}  // namespace

namespace scpt {

// a value of the four corners of a quad made narrower towards the middle, or wider
static void ScaleQuad(uint32_t value, float by) {
    for (int i = 0; i < 4; i++) {
        float& x = G<float>(value + i * kFadeVertex);
        x = 320.0f + (x - 320.0f) * by;
    }
}

// black beside a stage's texture, and the title's own again
static void Border(uint32_t stage, bool on) {
    static uint32_t colour = 0;
    uint32_t& now = d3d::State().tss[stage][gpu::kTssBorderColor];
    if (on) colour = now;
    now = on ? 0xFF000000 : colour;
    W32(kTextureStates + stage * kStageStates, on ? kWrapBorder : kWrapClamp);
}

// The loading screen comes and goes in loops of the title's own, each about half a second. The wide world and the 4:3
// picture show in one wide frame there: the picture's texture is laid over the frame narrower, black beside it.
static bool LoadingFade(X86Context& ctx, bool last_wide) {
    static bool wide = false;
    uint32_t from = R32(ctx.esp), frame = ctx.esp + 8;  // (the caller's, after Swap's argument)
    float k = app::Narrow();
    if (from == kFadeOutSwap) {
        // the world's last frame, less of it each time (edi, 255 to 0), over the picture and a line of text on it
        constexpr uint32_t kFull = 255;
        uint32_t left = ctx.edi;
        if (left == kFull) wide = last_wide;
        if (wide && (left == kFull || !left)) {
            ScaleQuad(kPictureQuad + kFadeU, left ? 1.0f / k : k);
            ScaleQuad(frame + kTextQuad, left ? k : 1.0f / k);
            Border(0, left != 0);
        }
        return wide;
    }
    if (from == kFadeInSwap) {
        // the frame shown last (the second of the quad's two textures) with more of the world each time. The first is
        // the picture alone, 4:3; the next takes it narrower, and from then on it is as wide as the world. (Before
        // the main menu, a 4:3 picture itself, all stays 4:3.)
        uint32_t u = frame + kFadeQuad + kFadeU2;
        bool first = g_world, narrowed = G<float>(u) < 0.0f;
        if (first) wide = !g_menu;
        if ((first && wide) || narrowed) {
            ScaleQuad(u, narrowed ? k : 1.0f / k);
            Border(1, !narrowed);
        }
        return wide && !first;
    }
    wide = false;
    return false;
}

void FrameShape(X86Context& ctx) {
    static bool last_wide = false;
    // (menus and loading screens over the whole screen: nothing but a movie is 4:3)
    bool wide = Wide() && !app::Get().menus_stretched, fade = wide && LoadingFade(ctx, last_wide);
    if (wide) last_wide = fade || (g_world && !g_menu && !g_movie && !g_player && R32(ctx.esp) != kFadeInSwap);
    if (g_movie || g_player || (wide && !last_wide)) gpu::g_splash_next = true;
    g_world = g_menu = g_movie = false;
}

}  // namespace scpt

// FCameraSceneNode::UpdateMatrices, thiscall ret 4
X86_EXTERN_FUNC(__imp__sub_000D6240);
X86_FUNC(sub_000D6240) {
    uint32_t node = ctx.ecx, viewport = R32(node + kNodeViewport);
    if (viewport && R32(viewport + kViewportWidth) >= 640) g_world = true;
    if (!Reshaped()) {
        __imp__sub_000D6240(ctx, base);
        return;
    }
    // the angle is the game's again after it: it also picks by it what a scope shows
    float fov = G<float>(node + kNodeFov), shape = G<float>(kShapeConstant);
    G<float>(node + kNodeFov) = std::atan(WidenedTan(fov * kHalfRadians)) / kHalfRadians;
    G<float>(kShapeConstant) = app::Aspect();
    __imp__sub_000D6240(ctx, base);
    G<float>(node + kNodeFov) = fov;
    G<float>(kShapeConstant) = shape;
}

// FPerspectiveMatrix(half angle, width, height, near, far), thiscall ret 0x14: the passes drawn with a depth of their
// own make the camera's projection again, from its angle
X86_EXTERN_FUNC(__imp__sub_000D0F90);
X86_FUNC(sub_000D0F90) {
    constexpr uint32_t kDepthPass = 0xEA205;
    if (R32(ctx.esp) == kDepthPass && Reshaped()) {
        G<float>(ctx.esp + 4) = std::atan(WidenedTan(G<float>(ctx.esp + 4)));
        G<float>(ctx.esp + 0xC) *= kGameShape / app::Aspect();
    }
    __imp__sub_000D0F90(ctx, base);
}

// UObject::ProcessInternal(FFrame& Stack, void* Result), thiscall ret 8: a script function's code run
X86_EXTERN_FUNC(__imp__sub_000321A0);
X86_FUNC(sub_000321A0) {
    constexpr uint32_t kFrameNode = 4;
    Running here{R32(R32(ctx.esp + 4) + kFrameNode), g_running};
    g_running = &here;
    __imp__sub_000321A0(ctx, base);
    g_running = here.caller;
}

// FCanvasUtil::DrawTile(X1, Y1, X2, Y2, U1, V1, U2, V2, Z, Material, Colour, 0), thiscall ret 0x30, U and V in texels
X86_EXTERN_FUNC(__imp__sub_000E0F60);
X86_FUNC(sub_000E0F60) {
    constexpr uint32_t kFrame = 4 + 0x30;
    // the canvas' own: the renderer's passes over the whole frame come from elsewhere
    constexpr uint32_t kCanvasTile = 0x8C788;
    constexpr float kWidth = 640.0f, kHeight = 480.0f, kInside = 2.5f, kOver = 2.0f;
    float *x1 = &G<float>(ctx.esp + 4), *x2 = &G<float>(ctx.esp + 0xC);
    bool left = *x1 <= 0.0f, right = *x2 >= kWidth, canvas = R32(ctx.esp) == kCanvasTile;
    // (the menus are drawn by the title's own code, the main one before a level of its own)
    if (canvas && !g_running && (*x1 == 0.0f || *x2 == kWidth)) g_menu = true;
    if (!g_world || g_menu || g_movie || !Wide() || (left && right) || R32(ctx.ecx + 0x18) != uint32_t(kWidth)) {
        __imp__sub_000E0F60(ctx, base);
        return;
    }
    left |= *x2 <= 0.0f, right |= *x1 >= kWidth;
    Anchor anchor = left || right ? Anchor::Centre : ElementAnchor();
    float at = anchor == Anchor::Left ? 0.0f : anchor == Anchor::Right ? kWidth : kWidth / 2, k = app::Narrow();
    float from = *x1, to = *x2;
    *x1 = at + (from - at) * k;
    *x2 = at + (to - at) * k;
    if (canvas && (from == 0.0f || to == kWidth)) {
        // from the tile's edge to the frame's: the colour of the tile's outer corner, a little inside and laid a
        // little over the tile, whose last column lets the world through
        uint32_t util = ctx.ecx, sp = ctx.esp;
        ctx.esp -= kFrame;
        std::memcpy(HostPtr(ctx.esp), HostPtr(sp), kFrame);
        auto arg = [&](int n) -> float& { return G<float>(ctx.esp + 4 + 4 * n); };
        auto inside = [](float from, float to) { return from + (to < from ? -kInside : kInside); };
        if (from == 0.0f) {
            arg(2) = *x1 + kOver;
            arg(0) = 0.0f;
            arg(4) = arg(6) = inside(arg(4), arg(6));
        } else {
            arg(0) = *x2 - kOver;
            arg(2) = kWidth;
            arg(4) = arg(6) = inside(arg(6), arg(4));
        }
        bool top = arg(1) <= 0.0f, bottom = arg(3) >= kHeight;
        if (top != bottom) arg(5) = arg(7) = top ? inside(arg(5), arg(7)) : inside(arg(7), arg(5));
        __imp__sub_000E0F60(ctx, base);
        ctx.esp = sp;
        ctx.ecx = util;
    }
    __imp__sub_000E0F60(ctx, base);
}

// the two movie players: the canvas' own
X86_EXTERN_FUNC(__imp__sub_00157760);
X86_FUNC(sub_00157760) {
    uint32_t bink = R32(R32(ctx.esp + 4) + 0x98);
    if (bink && R32(bink) >= 640) g_movie = true;
    __imp__sub_00157760(ctx, base);
}

// and the full screen one, which copies each picture into the frame and presents it until the movie is over
X86_EXTERN_FUNC(__imp__sub_00013DB0);
X86_FUNC(sub_00013DB0) {
    g_player = true;
    __imp__sub_00013DB0(ctx, base);
    g_player = false;
}
