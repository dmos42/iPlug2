/*
 ==============================================================================

 This file is part of the iPlug 2 library. Copyright (C) the iPlug 2 developers.

 See LICENSE.txt for  more info.

 ==============================================================================
*/

/**
 * @file
 * @brief Linux (native Wayland / xdg-shell / EGL / NanoVG) implementation of the
 * IGraphics platform layer.
 *
 * Everything wayland-client related lives in this translation unit; the X11
 * layer (IGraphicsLinux.cpp) dispatches here when an editor is opened with no
 * parent on a Wayland session - see IGraphicsWayland.h for the dispatch rule
 * and the design notes.
 */

#include "IGraphicsWayland.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <thread>
#include <vector>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef EGL_PLATFORM_WAYLAND
#define EGL_PLATFORM_WAYLAND EGL_PLATFORM_WAYLAND_EXT
#endif

#include <wayland-client.h>
#include <wayland-client-protocol.h>
#include <wayland-cursor.h>
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "wayland/xdg-shell-client-protocol.h"
#include "wayland/viewporter-client-protocol.h"
#include "wayland/fractional-scale-unstable-v1-client-protocol.h"
#include "wayland/xdg-decoration-unstable-v1-client-protocol.h"

BEGIN_IPLUG_NAMESPACE
BEGIN_IGRAPHICS_NAMESPACE

// MARK: - Constants

// Wayland reports fractional scales in units of 1/120.
constexpr double kFractionalScaleUnit = 120.0;

// One wheel detent as libinput reports it through the axis value.
constexpr double kWheelDetent = 10.0;

constexpr int kDoubleClickIntervalMS = 400;
constexpr double kDoubleClickDistancePx = 6.0;

// evdev button codes the pointer button event carries.
constexpr uint32_t kBtnLeft = 0x110;
constexpr uint32_t kBtnRight = 0x111;
constexpr uint32_t kBtnMiddle = 0x112;

// Connect must not hang on a compositor that never configures the surface.
constexpr int kConnectTimeoutMS = 2000;

/** Nonzero while a top-level editor window exists. The stand-alone's host,
 * which creates no window of its own on Wayland (the editor's xdg_toplevel is
 * the window the user sees), watches this through dlsym() on the module handle
 * to learn what its X11 path learns from DestroyNotify: that the user closed
 * the window and the application should stop. */
static std::atomic<int> gTopLevelEditorOpen { 0 };

extern "C"
{
  /** Documented internal hook, looked up with dlsym() by the VoLum stand-alone.
   * Returns nonzero while an editor window opened with no parent is alive. */
  int IPlugLinuxEditorWindowIsOpen(void)
  {
    return gTopLevelEditorOpen.load();
  }
}

// MARK: - Small helpers

static unsigned long long NowMs()
{
  return static_cast<unsigned long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

/** The scale the session currently wants the buffer drawn at: the fractional
 * protocol's answer when it exists, else the output's integer scale, else 1. */
double WaylandEditor::SessionRenderScale(const WaylandEditor& self)
{
  if (self.mPreferredScale > 0.0)
    return self.mPreferredScale;

  if (self.mOutputScale > 0.f)
    return static_cast<double>(self.mOutputScale);

  return 1.0;
}

int WaylandEditor::BufferScaleRounded(const WaylandEditor& self)
{
  return std::max(1, static_cast<int>(std::lround(SessionRenderScale(self))));
}

// MARK: - Key translation

// xkbcommon's keysyms carry the same values as X11's, so the VK table the X11
// layer fills from <X11/keysym.h> applies verbatim - only the macro names and
// the state type differ.
static int XkbKeysymToVK(xkb_keysym_t keysym)
{
  switch (keysym)
  {
    case XKB_KEY_Shift_L: case XKB_KEY_Shift_R: return 16;
    case XKB_KEY_Control_L: case XKB_KEY_Control_R: return 17;
    case XKB_KEY_Alt_L: case XKB_KEY_Alt_R: case XKB_KEY_Menu: return 18;
    case XKB_KEY_BackSpace: return 8;
    case XKB_KEY_Tab: return 9;
    case XKB_KEY_Clear: return 12;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: return 13;
    case XKB_KEY_Pause: return 19;
    case XKB_KEY_Caps_Lock: return 20;
    case XKB_KEY_Escape: return 27;
    case XKB_KEY_space: return 32;
    case XKB_KEY_Prior: return 33;
    case XKB_KEY_Next: return 34;
    case XKB_KEY_End: return 35;
    case XKB_KEY_Home: return 36;
    case XKB_KEY_Left: return 37;
    case XKB_KEY_Up: return 38;
    case XKB_KEY_Right: return 39;
    case XKB_KEY_Down: return 40;
    case XKB_KEY_Select: return 41;
    case XKB_KEY_Print: return 42;
    case XKB_KEY_Execute: return 43;
    case XKB_KEY_Insert: return 45;
    case XKB_KEY_Delete: return 46;
    case XKB_KEY_Help: return 47;
    case XKB_KEY_Num_Lock: return 144;
    case XKB_KEY_Scroll_Lock: return 145;
    case XKB_KEY_KP_Multiply: return 106;
    case XKB_KEY_KP_Add: return 107;
    case XKB_KEY_KP_Subtract: return 109;
    case XKB_KEY_KP_Decimal: return 110;
    case XKB_KEY_KP_Divide: return 111;
    default: break;
  }

  if (keysym >= XKB_KEY_F1 && keysym <= XKB_KEY_F12)
    return 112 + static_cast<int>(keysym - XKB_KEY_F1);

  if (keysym >= XKB_KEY_KP_0 && keysym <= XKB_KEY_KP_9)
    return 96 + static_cast<int>(keysym - XKB_KEY_KP_0);

  if (keysym >= XKB_KEY_a && keysym <= XKB_KEY_z)
    return toupper(static_cast<int>(keysym));

  if ((keysym >= XKB_KEY_A && keysym <= XKB_KEY_Z) || (keysym >= XKB_KEY_0 && keysym <= XKB_KEY_9))
    return static_cast<int>(keysym);

  return 0;
}

static xkb_mod_index_t XkbModIndex(xkb_keymap* keymap, const char* name, const char* fallback)
{
  xkb_mod_index_t idx = xkb_keymap_mod_get_index(keymap, name);

  if (idx == XKB_MOD_INVALID && fallback)
    idx = xkb_keymap_mod_get_index(keymap, fallback);

  return idx == XKB_MOD_INVALID ? 0 : idx;
}

// MARK: - Cursor names

static const char* CursorNameFor(ECursor cursorType)
{
  switch (cursorType)
  {
    case ECursor::IBEAM: return "text";
    case ECursor::WAIT: return "wait";
    case ECursor::CROSS: return "crosshair";
    case ECursor::UPARROW: return "default";
    case ECursor::SIZENWSE: return "nwse-resize";
    case ECursor::SIZENESW: return "nesw-resize";
    case ECursor::SIZEWE: return "ew-resize";
    case ECursor::SIZENS: return "ns-resize";
    case ECursor::SIZEALL: return "move";
    case ECursor::INO: return "not-allowed";
    case ECursor::HAND: return "pointer";
    case ECursor::APPSTARTING: return "wait";
    case ECursor::HELP: return "help";
    case ECursor::ARROW:
    default: return "default";
  }
}

// MARK: - Listener tables

static const wl_registry_listener kRegistryListener = {
  WaylandEditor::RegistryGlobal,   // global
  WaylandEditor::RegistryRemove,   // global_remove
};

static const xdg_wm_base_listener kWmBaseListener = {
  WaylandEditor::WmBasePing,       // ping
};

static const xdg_surface_listener kXdgSurfaceListener = {
  WaylandEditor::XdgSurfaceConfigure, // configure
};

static const xdg_toplevel_listener kToplevelListener = {
  WaylandEditor::ToplevelConfigure,   // configure
  WaylandEditor::ToplevelClose,       // close
  WaylandEditor::ToplevelConfigureBounds, // configure_bounds (xdg-shell v4+)
  WaylandEditor::ToplevelWmCapabilities,  // wm_capabilities (xdg-shell v5+)
};

static const wl_seat_listener kSeatListener = {
  WaylandEditor::SeatCapabilities,    // capabilities
  WaylandEditor::SeatName,            // name
};

static const wl_output_listener kOutputListener = {
  WaylandEditor::OutputGeometry,      // geometry
  WaylandEditor::OutputMode,          // mode
  WaylandEditor::OutputDone,          // done
  WaylandEditor::OutputScale,         // scale
  WaylandEditor::OutputName,          // name (wl_output v2+)
  WaylandEditor::OutputDescription,   // description (wl_output v2+)
};

static const wp_fractional_scale_v1_listener kFractionalListener = {
  WaylandEditor::FractionalPreferredScale, // preferred_scale
};

static const wl_pointer_listener kPointerListener = {
  WaylandEditor::PointerEnter,        // enter
  WaylandEditor::PointerLeave,        // leave
  WaylandEditor::PointerMotion,       // motion
  WaylandEditor::PointerButton,       // button
  WaylandEditor::PointerAxis,         // axis
  WaylandEditor::PointerFrame,        // frame
  WaylandEditor::PointerAxisSource,   // axis_source
  WaylandEditor::PointerAxisStop,     // axis_stop
  WaylandEditor::PointerAxisDiscrete, // axis_discrete
};

static const wl_keyboard_listener kKeyboardListener = {
  WaylandEditor::KeyboardKeymap,      // keymap
  WaylandEditor::KeyboardEnter,       // enter
  WaylandEditor::KeyboardLeave,       // leave
  WaylandEditor::KeyboardKey,         // key
  WaylandEditor::KeyboardModifiers,   // modifiers
  WaylandEditor::KeyboardRepeatInfo,  // repeat_info
};

static const wl_data_offer_listener kDataOfferListener = {
  WaylandEditor::DataOfferOffer,      // offer
  WaylandEditor::DataOfferSourceActions, // source_actions
  WaylandEditor::DataOfferAction,     // action
};

static const wl_data_device_listener kDataDeviceListener = {
  WaylandEditor::DataDeviceDataOffer, // data_offer
  WaylandEditor::DataDeviceEnter,     // enter
  WaylandEditor::DataDeviceLeave,     // leave
  WaylandEditor::DataDeviceMotion,    // motion
  WaylandEditor::DataDeviceDrop,      // drop
  WaylandEditor::DataDeviceSelection, // selection
};

static const wl_data_source_listener kDataSourceListener = {
  WaylandEditor::DataSourceTarget,    // target
  WaylandEditor::DataSourceSend,      // send
  WaylandEditor::DataSourceCancelled, // cancelled
  WaylandEditor::DataSourceDndDropPerformed, // dnd_drop_performed (v3+)
  WaylandEditor::DataSourceDndFinished,      // dnd_finished (v3+)
  WaylandEditor::DataSourceAction,           // action (v3+)
};

// MARK: - Life cycle

WaylandEditor::WaylandEditor(IGraphicsLinux* pGraphics)
: mG(pGraphics)
{
  // The plug-in scale this editor was constructed with, kept absolute across
  // scale updates: the session's scale multiplies it, it never replaces it.
  mInitialScale = mG->GetScreenScale();
}

WaylandEditor::~WaylandEditor()
{
  // The UI thread has already torn the connection down by the time the owner
  // deletes this; nothing Wayland may be touched here.
}

bool WaylandEditor::ShouldUseWayland(void* pParent)
{
  // A parent pointer is a host container: X11/XEmbed, whatever the session is.
  // Only a top-level editor - what the stand-alone opens - can be native.
  if (pParent)
    return false;

  if (const char* backend = getenv("VOLUM_BACKEND"))
  {
    if (!strcmp(backend, "x11"))
      return false;

    if (!strcmp(backend, "wayland"))
      return true;
  }

  return getenv("WAYLAND_DISPLAY") != nullptr || getenv("WAYLAND_SOCKET") != nullptr;
}

bool WaylandEditor::SessionExists()
{
  wl_display* display = wl_display_connect(nullptr);

  if (!display)
    return false;

  wl_display_disconnect(display);
  return true;
}

// MARK: - Registry

void WaylandEditor::RegistryGlobal(void* data, wl_registry* registry, uint32_t name, const char* interface,
                                   uint32_t version)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);

  if (!strcmp(interface, wl_compositor_interface.name) && version >= 4)
    self->mCompositor = static_cast<wl_compositor*>(wl_registry_bind(registry, name, &wl_compositor_interface, 4));
  else if (!strcmp(interface, wl_shm_interface.name))
    self->mShm = static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
  else if (!strcmp(interface, wl_seat_interface.name))
    // v5 brings the frame events that batch the wheel; newer versions would
    // hand us events this code has never seen, so the cap is the version bound.
    self->mSeat = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 5u)));
  else if (!strcmp(interface, wl_output_interface.name) && !self->mOutput)
    self->mOutput = static_cast<wl_output*>(wl_registry_bind(registry, name, &wl_output_interface, std::min(version, 3u)));
  else if (!strcmp(interface, wl_data_device_manager_interface.name))
    self->mDataDeviceManager =
        static_cast<wl_data_device_manager*>(wl_registry_bind(registry, name, &wl_data_device_manager_interface, 3));
  else if (!strcmp(interface, xdg_wm_base_interface.name))
    self->mWmBase = static_cast<xdg_wm_base*>(wl_registry_bind(registry, name, &xdg_wm_base_interface, std::min(version, 5u)));
  else if (!strcmp(interface, wp_viewporter_interface.name))
    self->mViewporter = static_cast<wp_viewporter*>(wl_registry_bind(registry, name, &wp_viewporter_interface, 1));
  else if (!strcmp(interface, wp_fractional_scale_manager_v1_interface.name))
    self->mFractionalManager = static_cast<wp_fractional_scale_manager_v1*>(
        wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, 1));
  else if (!strcmp(interface, zxdg_decoration_manager_v1_interface.name))
    self->mDecorationManager = static_cast<zxdg_decoration_manager_v1*>(
        wl_registry_bind(registry, name, &zxdg_decoration_manager_v1_interface, 1));
}

void WaylandEditor::RegistryRemove(void* data, wl_registry* registry, uint32_t name)
{
  // The globals this layer holds are the session's own - a compositor that
  // removes them mid-session is tearing everything down anyway.
}

void WaylandEditor::WmBasePing(void* data, xdg_wm_base* wmBase, uint32_t serial)
{
  xdg_wm_base_pong(wmBase, serial);
}

// MARK: - Output and scale

void WaylandEditor::OutputGeometry(void* data, wl_output* output, int32_t x, int32_t y, int32_t physicalWidth,
                                   int32_t physicalHeight, int32_t subpixel, const char* make, const char* model,
                                   int32_t transform)
{
}

void WaylandEditor::OutputMode(void* data, wl_output* output, uint32_t flags, int32_t width, int32_t height,
                               int32_t refresh)
{
}

void WaylandEditor::OutputDone(void* data, wl_output* output)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);

  // Without fractional-scale-v1 the integer output scale is all the session
  // says; with it, preferred_scale wins and the integer scale is the fallback.
  if (!self->mFractional && self->mOutputScale > 0.f && self->mConfigured)
    self->ApplyScale(self->mOutputScale);
}

void WaylandEditor::OutputScale(void* data, wl_output* output, int32_t factor)
{
  static_cast<WaylandEditor*>(data)->mOutputScale = static_cast<float>(factor);
}

void WaylandEditor::OutputName(void* data, wl_output* output, const char* name)
{}

void WaylandEditor::OutputDescription(void* data, wl_output* output, const char* description)
{}

void WaylandEditor::FractionalPreferredScale(void* data, wp_fractional_scale_v1* fractional, uint32_t scale120)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);
  const double scale = static_cast<double>(scale120) / kFractionalScaleUnit;

  if (scale <= 0.0)
    return;

  self->mPreferredScale = scale;

  if (self->mConfigured && fabs(scale - self->mSessionScale) > 0.001)
    self->ApplyScale(static_cast<float>(scale));
}

// MARK: - Session scale

void WaylandEditor::ApplyScale(float sessionScale)
{
  mSessionScale = sessionScale;

  if (!mG)
    return;

  // The same point in the sequence where the X11 layer re-reads XSETTINGS: the
  // detected scale is the plug-in scale times the session's, and SetScreenScale()
  // then pushes it through PlatformResize(), DrawResize() and OnRescale in one go.
  mG->SetDetectedScreenScale(mInitialScale * mSessionScale);
  mG->SetScreenScale(mG->GetScreenScale());
  UpdateCursorTheme();
}

// MARK: - Connect / disconnect

bool WaylandEditor::Connect()
{
  mDisplay = wl_display_connect(nullptr);

  if (!mDisplay)
  {
    DBGMSG("IGraphicsWayland: wl_display_connect failed (is WAYLAND_DISPLAY set?)\n");
    return false;
  }

  mRegistry = wl_display_get_registry(mDisplay);
  wl_registry_add_listener(mRegistry, &kRegistryListener, this);
  wl_display_roundtrip(mDisplay);

  if (!mCompositor || !mShm || !mWmBase)
  {
    DBGMSG("IGraphicsWayland: the session lacks compositor/shm/xdg_wm_base\n");
    return false;
  }

  xdg_wm_base_add_listener(mWmBase, &kWmBaseListener, this);

  if (mSeat)
  {
    wl_seat_add_listener(mSeat, &kSeatListener, this);
    wl_display_roundtrip(mDisplay); // capabilities arrive before we ask for devices

    if ((mSeatCapabilities & WL_SEAT_CAPABILITY_POINTER) && !mPointer)
    {
      mPointer = wl_seat_get_pointer(mSeat);
      wl_pointer_add_listener(mPointer, &kPointerListener, this);
    }

    if ((mSeatCapabilities & WL_SEAT_CAPABILITY_KEYBOARD) && !mKeyboard)
    {
      mKeyboard = wl_seat_get_keyboard(mSeat);
      wl_keyboard_add_listener(mKeyboard, &kKeyboardListener, this);
    }

    if (mDataDeviceManager && !mDataDevice)
    {
      mDataDevice = wl_data_device_manager_get_data_device(mDataDeviceManager, mSeat);
      wl_data_device_add_listener(mDataDevice, &kDataDeviceListener, this);
    }
  }

  if (mOutput)
    wl_output_add_listener(mOutput, &kOutputListener, this);

  mXkbContext = xkb_context_new(XKB_CONTEXT_NO_FLAGS);

  // The screen scale the session advertises, read before the window exists -
  // the same point in the sequence the X11 layer reads XSETTINGS at. The
  // editor's own scale is the plug-in scale it was constructed with times the
  // session's; VOLUM_SCREEN_SCALE overrides the session's, as on X11.
  bool scaleOverridden = false;

  if (const char* forced = getenv("VOLUM_SCREEN_SCALE"))
  {
    char* end = nullptr;
    const float value = strtof(forced, &end);

    if (end != forced && *end == '\0' && value >= 0.5f && value <= 8.f)
    {
      mSessionScale = value;
      scaleOverridden = true;
    }
  }

  if (!scaleOverridden && mPreferredScale <= 0.0 && mOutputScale > 0.f)
    mSessionScale = mOutputScale;

  mG->SetDetectedScreenScale(mInitialScale * mSessionScale);

  // The window: a wl_surface with an xdg_toplevel role. Fractional scaling and
  // the viewport attach before the role, as the protocol requires, and
  // server-side decorations are requested when the compositor offers them.
  mSurface = wl_compositor_create_surface(mCompositor);

  if (!mSurface)
  {
    DBGMSG("IGraphicsWayland: wl_compositor_create_surface failed\n");
    return false;
  }

  if (mFractionalManager)
  {
    mFractional = wp_fractional_scale_manager_v1_get_fractional_scale(mFractionalManager, mSurface);
    wp_fractional_scale_v1_add_listener(mFractional, &kFractionalListener, this);
  }

  if (mViewporter)
    mViewport = wp_viewporter_get_viewport(mViewporter, mSurface);

  mXdgSurface = xdg_wm_base_get_xdg_surface(mWmBase, mSurface);
  xdg_surface_add_listener(mXdgSurface, &kXdgSurfaceListener, this);
  mToplevel = xdg_surface_get_toplevel(mXdgSurface);
  xdg_toplevel_add_listener(mToplevel, &kToplevelListener, this);
  xdg_toplevel_set_title(mToplevel, "VoLum");
  xdg_toplevel_set_app_id(mToplevel, "com.github.guitarlum.VoLum");

  if (mDecorationManager)
  {
    mDecoration = zxdg_decoration_manager_v1_get_toplevel_decoration(mDecorationManager, mToplevel);

    if (mDecoration)
      zxdg_toplevel_decoration_v1_set_mode(mDecoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
  }

  wl_surface_commit(mSurface);

  // The initial commit is empty: xdg_shell answers with a configure that must
  // be acknowledged before any buffer may be attached.
  const auto configureDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kConnectTimeoutMS);

  while (!mConfigured && mG->mUIThreadRun && std::chrono::steady_clock::now() < configureDeadline)
  {
    if (wl_display_roundtrip(mDisplay) < 0)
    {
      DBGMSG("IGraphicsWayland: the connection broke while waiting for the first configure\n");
      return false;
    }
  }

  if (!mConfigured)
  {
    DBGMSG("IGraphicsWayland: no configure event within %d ms\n", kConnectTimeoutMS);
    return false;
  }

  // preferred_scale may have arrived with the configure roundtrips.
  if (!scaleOverridden && mPreferredScale > 0.0)
  {
    mSessionScale = static_cast<float>(mPreferredScale);
    mG->SetDetectedScreenScale(mInitialScale * mSessionScale);
  }

  // Surface size in logical pixels: one editor unit times the plug-in scale.
  // The buffer is that times the session's scale, so on a 2x desktop the
  // compositor scales the buffer down to the logical size and the editor is
  // as sharp as the desktop is.
  mLogicalWidth = std::max(1, static_cast<int>(std::lround(static_cast<double>(mG->WindowWidth()) * mInitialScale)));
  mLogicalHeight = std::max(1, static_cast<int>(std::lround(static_cast<double>(mG->WindowHeight()) * mInitialScale)));

  // VoLum: the stand-alone window keeps the size the editor opens with. min =
  // max tells the compositor not to offer interactive resizing - the edges and
  // the maximize button become no-ops - so the surface the editor commits is
  // always the window the compositor shows. The size still moves when the
  // editor itself changes it (the corner resizer): PlatformResize() re-locks
  // the new logical size before the buffer goes out.
  xdg_toplevel_set_min_size(mToplevel, mLogicalWidth, mLogicalHeight);
  xdg_toplevel_set_max_size(mToplevel, mLogicalWidth, mLogicalHeight);

  const double renderScale = SessionRenderScale(*this);
  const int bufferWidth = std::max(1, static_cast<int>(std::lround(mLogicalWidth * renderScale)));
  const int bufferHeight = std::max(1, static_cast<int>(std::lround(mLogicalHeight * renderScale)));

  mEglWindow = wl_egl_window_create(mSurface, bufferWidth, bufferHeight);

  if (!mEglWindow)
  {
    DBGMSG("IGraphicsWayland: wl_egl_window_create failed\n");
    return false;
  }

  if (mViewport)
    wp_viewport_set_destination(mViewport, mLogicalWidth, mLogicalHeight);
  else if (mSessionScale > 1.f)
    wl_surface_set_buffer_scale(mSurface, BufferScaleRounded(*this));

  // EGL: a display on the wayland connection, a window config, a GL 2.1
  // compatibility context - the profile NanoVG's GL2 backend is built for.
  mEglDisplay = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND, mDisplay, nullptr);

  if (!mEglDisplay)
  {
    DBGMSG("IGraphicsWayland: eglGetPlatformDisplay failed\n");
    return false;
  }

  EGLint major = 0, minor = 0;

  if (!eglInitialize(static_cast<EGLDisplay>(mEglDisplay), &major, &minor))
  {
    DBGMSG("IGraphicsWayland: eglInitialize failed\n");
    return false;
  }

  eglBindAPI(EGL_OPENGL_API);

  const EGLint configAttribs[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                                   EGL_RED_SIZE, 8,
                                   EGL_GREEN_SIZE, 8,
                                   EGL_BLUE_SIZE, 8,
                                   EGL_ALPHA_SIZE, 8,
                                   EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                                   EGL_NONE };

  EGLConfig config = nullptr;
  EGLint nConfigs = 0;

  if (!eglChooseConfig(static_cast<EGLDisplay>(mEglDisplay), configAttribs, &config, 1, &nConfigs) || nConfigs < 1)
  {
    DBGMSG("IGraphicsWayland: no EGL window config\n");
    return false;
  }

  mEglConfig = config;

  const EGLint contextAttribs[] = { EGL_CONTEXT_MAJOR_VERSION, 2,
                                    EGL_CONTEXT_MINOR_VERSION, 1,
                                    EGL_NONE };

  mEglContext = eglCreateContext(static_cast<EGLDisplay>(mEglDisplay), config, EGL_NO_CONTEXT, contextAttribs);

  if (!mEglContext)
  {
    // Some drivers only hand out a context when no version is requested at all.
    mEglContext = eglCreateContext(static_cast<EGLDisplay>(mEglDisplay), config, EGL_NO_CONTEXT, nullptr);
  }

  if (!mEglContext)
  {
    DBGMSG("IGraphicsWayland: could not create an EGL context\n");
    return false;
  }

  mEglSurface = eglCreatePlatformWindowSurface(static_cast<EGLDisplay>(mEglDisplay), config, mEglWindow, nullptr);

  if (!mEglSurface)
  {
    DBGMSG("IGraphicsWayland: eglCreatePlatformWindowSurface failed\n");
    return false;
  }

  return true;
}

void WaylandEditor::Disconnect()
{
  DestroyGLContext();

  if (mEglWindow)
  {
    wl_egl_window_destroy(static_cast<wl_egl_window*>(mEglWindow));
    mEglWindow = nullptr;
  }

  if (mBlankBuffer)
  {
    wl_buffer_destroy(mBlankBuffer);
    mBlankBuffer = nullptr;
  }

  if (mBlankPool)
  {
    wl_shm_pool_destroy(mBlankPool);
    mBlankPool = nullptr;
  }

  if (mBlankData)
  {
    munmap(mBlankData, 4);
    mBlankData = nullptr;
  }

  if (mCursorTheme)
  {
    wl_cursor_theme_destroy(static_cast<wl_cursor_theme*>(mCursorTheme));
    mCursorTheme = nullptr;
  }

  if (mDataSource)
  {
    wl_data_source_destroy(mDataSource);
    mDataSource = nullptr;
  }

  if (mSelectionOffer)
  {
    wl_data_offer_destroy(mSelectionOffer);
    mSelectionOffer = nullptr;
  }

  if (mDataDevice)
  {
    wl_data_device_release(mDataDevice);
    mDataDevice = nullptr;
  }

  if (mDecoration)
  {
    zxdg_toplevel_decoration_v1_destroy(mDecoration);
    mDecoration = nullptr;
  }

  if (mToplevel)
  {
    xdg_toplevel_destroy(mToplevel);
    mToplevel = nullptr;
  }

  if (mXdgSurface)
  {
    xdg_surface_destroy(mXdgSurface);
    mXdgSurface = nullptr;
  }

  if (mFractional)
  {
    wp_fractional_scale_v1_destroy(mFractional);
    mFractional = nullptr;
  }

  if (mViewport)
  {
    wp_viewport_destroy(mViewport);
    mViewport = nullptr;
  }

  if (mSurface)
  {
    wl_surface_destroy(mSurface);
    mSurface = nullptr;
  }

  if (mKeyboard)
  {
    wl_keyboard_release(mKeyboard);
    mKeyboard = nullptr;
  }

  if (mPointer)
  {
    wl_pointer_release(mPointer);
    mPointer = nullptr;
  }

  if (mXkbState)
  {
    xkb_state_unref(static_cast<xkb_state*>(mXkbState));
    mXkbState = nullptr;
  }

  if (mXkbKeymap)
  {
    xkb_keymap_unref(static_cast<xkb_keymap*>(mXkbKeymap));
    mXkbKeymap = nullptr;
  }

  if (mXkbContext)
  {
    xkb_context_unref(static_cast<xkb_context*>(mXkbContext));
    mXkbContext = nullptr;
  }

  if (mOutput)
  {
    wl_output_destroy(mOutput);
    mOutput = nullptr;
  }

  if (mSeat)
  {
    wl_seat_release(mSeat);
    mSeat = nullptr;
  }

  if (mDataDeviceManager)
  {
    wl_data_device_manager_destroy(mDataDeviceManager);
    mDataDeviceManager = nullptr;
  }

  if (mFractionalManager)
  {
    wp_fractional_scale_manager_v1_destroy(mFractionalManager);
    mFractionalManager = nullptr;
  }

  if (mViewporter)
  {
    wp_viewporter_destroy(mViewporter);
    mViewporter = nullptr;
  }

  if (mDecorationManager)
  {
    zxdg_decoration_manager_v1_destroy(mDecorationManager);
    mDecorationManager = nullptr;
  }

  if (mWmBase)
  {
    xdg_wm_base_destroy(mWmBase);
    mWmBase = nullptr;
  }

  if (mShm)
  {
    wl_shm_destroy(mShm);
    mShm = nullptr;
  }

  if (mCompositor)
  {
    wl_compositor_destroy(mCompositor);
    mCompositor = nullptr;
  }

  if (mRegistry)
  {
    wl_registry_destroy(mRegistry);
    mRegistry = nullptr;
  }

  if (mDisplay)
  {
    wl_display_disconnect(mDisplay);
    mDisplay = nullptr;
  }
}

// MARK: - UI thread

bool WaylandEditor::UIRoop()
{
  const auto framePeriod = std::chrono::milliseconds(1000 / (mG->mFPS > 0 ? mG->mFPS : 60));

  mG->mUIThreadId = std::this_thread::get_id();

  // From here on the iPlug2 idle timer's ticks run on this thread, as they do
  // in the X11 roop: drawing and OnIdle() must never overlap.
  mG->RegisterTimerDispatcher(true);

  const auto handoffDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);

  while (!mG->mTimerTickHandoff && std::chrono::steady_clock::now() < handoffDeadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));

  if (!mG->mTimerTickHandoff)
    DBGMSG("IGraphicsWayland: no idle tick has been handed over yet, the editor may race with the timer\n");

  if (!Connect())
  {
    mConnectFailed = true;
    Disconnect();
    mG->RegisterTimerDispatcher(false);
    return false;
  }

  // Same order as the X11 roop and IGraphicsWin::CreateWindow(): the context
  // is taken, the view initialized, the scale applied (which sizes the draw
  // context), then the delegate lays the control tree out before the first
  // draw. The context stays current across the layout, which loads control
  // bitmaps into GL textures.
  if (TakeGLContext())
  {
    mG->OnViewInitialized(nullptr);
    mG->SetScreenScale(mG->GetScreenScale());
    mG->GetDelegate()->LayoutUI(mG);
    mG->SetAllControlsDirty();
    DeactivateGLContext();
  }
  else
    fprintf(stderr, "IGraphicsWayland: no EGL context, the editor will stay blank\n");

  // Tell the plug-in its editor is open - the call the X11 roop makes, for the
  // same reason: OnUIOpen walks the control tree, which only exists now.
  mG->GetDelegate()->OnUIOpen();

  UpdateCursorTheme();
  gTopLevelEditorOpen = 1;
  mReady = true;

  // VoLum test instrumentation for the compositor-driven resize path, which no mouse can reach
  // headlessly. VOLUM_WL_TEST_MAXIMIZE=<seconds> asks the compositor to maximize the toplevel that
  // long after the editor opens (a real configure; shells that ignore maximize, e.g. kiosk, never
  // send one). VOLUM_WL_TEST_RESIZE=<seconds>:<w>x<h> applies a toplevel configure of that logical
  // size at that time, standing in for the compositor under shells that never resize the window.
  const char* testMaximize = getenv("VOLUM_WL_TEST_MAXIMIZE");
  const long maximizeAt = testMaximize ? strtol(testMaximize, nullptr, 10) : 0;

  long resizeAt = 0, resizeW = 0, resizeH = 0;
  const char* testResize = getenv("VOLUM_WL_TEST_RESIZE");

  if (testResize && sscanf(testResize, "%ld:%ldx%ld", &resizeAt, &resizeW, &resizeH) != 3)
  {
    fprintf(stderr, "VOLUM_WL_TEST_RESIZE attendu <secondes>:<w>x<h>, lu '%s'\n", testResize);
    testResize = nullptr;
  }

  const char* testClose = getenv("VOLUM_WL_TEST_CLOSE");
  const long closeAt = testClose ? strtol(testClose, nullptr, 10) : 0;

  // VOLUM_WL_TEST_DRAG=<seconds>:<w>x<h>[:<steps>] stands in for a compositor's interactive
  // title-bar drag: <steps> configures (60 by default) fired at frame pace, each one a little
  // closer to <w>x<h>, starting from the size the editor opened with.
  long dragAt = 0, dragW = 0, dragH = 0, dragSteps = 60;
  const char* testDrag = getenv("VOLUM_WL_TEST_DRAG");

  if (testDrag && sscanf(testDrag, "%ld:%ldx%ld:%ld", &dragAt, &dragW, &dragH, &dragSteps) < 3)
  {
    fprintf(stderr, "VOLUM_WL_TEST_DRAG attendu <secondes>:<w>x<h>[:<steps>], lu '%s'\n", testDrag);
    testDrag = nullptr;
    dragAt = 0;
  }

  long dragDone = 0;
  const int mStartLogicalWidth = mLogicalWidth, mStartLogicalHeight = mLogicalHeight;

  const auto runStart = std::chrono::steady_clock::now();
  bool didMaximize = false, didResize = false, didClose = false;
  long heartbeats = 0;
  const bool kHeartbeat = getenv("VOLUM_WL_TEST_HEARTBEAT") != nullptr;

  while (mG->mUIThreadRun && !mWindowClosed)
  {
    if (kHeartbeat && ++heartbeats % 300 == 0)
      fprintf(stderr, "[beat] iteration %ld\n", heartbeats);
    PumpEvents(framePeriod.count());
    OnDisplayTimer();

    if (closeAt > 0 && !didClose && mToplevel &&
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - runStart).count() >= closeAt)
    {
      fprintf(stderr, "[test] toplevel close\n");
      ToplevelClose(this, mToplevel);
      didClose = true;
    }

    const long elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - runStart).count();

    if (dragAt > 0 && dragDone < dragSteps && mToplevel && elapsed >= dragAt * 1000L)
    {
      // Interpolate from the opening logical size to the drag target, one configure per frame.
      const long step = dragDone + 1;
      const long w = mStartLogicalWidth + (dragW - mStartLogicalWidth) * step / dragSteps;
      const long h = mStartLogicalHeight + (dragH - mStartLogicalHeight) * step / dragSteps;
      ToplevelResized(static_cast<int>(w), static_cast<int>(h));
      ++dragDone;
    }

    if ((maximizeAt > 0 || resizeAt > 0) && !didMaximize)
    {
      if (maximizeAt > 0 && mToplevel && elapsed >= maximizeAt * 1000L)
      {
        fprintf(stderr, "[test] xdg_toplevel_set_maximized\n");
        xdg_toplevel_set_maximized(mToplevel);
        wl_display_flush(mDisplay);
        didMaximize = true;
      }

      if (resizeAt > 0 && !didResize && elapsed >= resizeAt * 1000L)
      {
        fprintf(stderr, "[test] configure %ld x %ld\n", resizeW, resizeH);
        ToplevelResized(static_cast<int>(resizeW), static_cast<int>(resizeH));
        didResize = true;
      }
    }
  }

  gTopLevelEditorOpen = 0;
  Disconnect();

  return true;
}

void WaylandEditor::PumpEvents(int timeoutMs)
{
  mG->DrainUITasks();

  if (!mDisplay)
    return;

  static const bool kPumpBeat = getenv("VOLUM_WL_TEST_HEARTBEAT") != nullptr;
  static int pumpCalls = 0;
  const bool beatThisCall = kPumpBeat && (++pumpCalls % 50 == 0);
  int beatSpins = 0;

  wl_display_dispatch_pending(mDisplay);

  while (wl_display_prepare_read(mDisplay) != 0)
  {
    ++beatSpins;
    wl_display_dispatch_pending(mDisplay);
  }

  if (beatThisCall)
    fprintf(stderr, "[pump] call %d spins %d\n", pumpCalls, beatSpins);

  if (wl_display_flush(mDisplay) < 0 && errno != EAGAIN)
  {
    fprintf(stderr, "IGraphicsWayland: display flush failed, errno=%d (%s)\n", errno, strerror(errno));
    wl_display_cancel_read(mDisplay);
    mWindowClosed = true;
    mG->mUIThreadRun = false;
    return;
  }

  struct pollfd pfd = { wl_display_get_fd(mDisplay), POLLIN, 0 };
  const int ret = poll(&pfd, 1, timeoutMs);

  if (beatThisCall)
    fprintf(stderr, "[pump] call %d poll -> %d\n", pumpCalls, ret);

  if (ret > 0)
  {
    if (wl_display_read_events(mDisplay) < 0)
    {
      fprintf(stderr, "IGraphicsWayland: display read_events failed, errno=%d (%s)\n", errno, strerror(errno));
      mWindowClosed = true;
      mG->mUIThreadRun = false;
    }
  }
  else
    wl_display_cancel_read(mDisplay);

  if (wl_display_dispatch_pending(mDisplay) < 0)
  {
    fprintf(stderr, "IGraphicsWayland: display dispatch failed, errno=%d (%s)\n", errno, strerror(errno));
    mWindowClosed = true;
    mG->mUIThreadRun = false;
  }

  mG->DrainUITasks();
}

// MARK: - GL context

bool WaylandEditor::TakeGLContext()
{
  if (mGLCurrent)
    return true;

  if (!mEglDisplay || !mEglSurface || !mEglContext)
    return false;

  if (!eglMakeCurrent(static_cast<EGLDisplay>(mEglDisplay), static_cast<EGLSurface>(mEglSurface),
                      static_cast<EGLSurface>(mEglSurface), static_cast<EGLContext>(mEglContext)))
  {
    fprintf(stderr, "IGraphicsWayland: eglMakeCurrent failed (%#.4x)\n", eglGetError());
    return false;
  }

  mGLCurrent = true;
  mG->mGLCurrent = true; // DrawResize()'s "was it already current" bookkeeping
  return true;
}

void WaylandEditor::DeactivateGLContext()
{
  if (!mGLCurrent)
    return;

  eglMakeCurrent(static_cast<EGLDisplay>(mEglDisplay), EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  mGLCurrent = false;
  mG->mGLCurrent = false;
}

void WaylandEditor::DestroyGLContext()
{
  if (!mEglDisplay)
    return;

  if (mGLCurrent)
  {
    eglMakeCurrent(static_cast<EGLDisplay>(mEglDisplay), EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    mGLCurrent = false;
    mG->mGLCurrent = false;
  }

  if (mEglContext)
  {
    eglDestroyContext(static_cast<EGLDisplay>(mEglDisplay), static_cast<EGLContext>(mEglContext));
    mEglContext = nullptr;
  }

  if (mEglSurface)
  {
    eglDestroySurface(static_cast<EGLDisplay>(mEglDisplay), static_cast<EGLSurface>(mEglSurface));
    mEglSurface = nullptr;
  }

  eglTerminate(static_cast<EGLDisplay>(mEglDisplay));
  eglReleaseThread();
  mEglDisplay = nullptr;
  mEglConfig = nullptr;
}

// MARK: - Sizing

void WaylandEditor::PlatformResize(bool parentHasResized)
{
  if (!mSurface || !mEglWindow)
    return;

  // Whatever the buffer turns out to be, the toplevel is re-locked to the
  // logical size it commits at, so the corner resizer's size changes move the
  // lock while the compositor's own proposals stay out.
  const int lockedWidth = mLogicalWidth;
  const int lockedHeight = mLogicalHeight;

  // The buffer tracks what the draw layer expects: platform pixels, the way
  // GLX's drawable does on X11. The visible size is separate - the viewport
  // destination when fractional scaling is in play, the buffer scale otherwise.
  const int bufferWidth = mG->PixelWidth();
  const int bufferHeight = mG->PixelHeight();

  if (bufferWidth <= 0 || bufferHeight <= 0)
    return;

  wl_egl_window_resize(static_cast<wl_egl_window*>(mEglWindow), bufferWidth, bufferHeight, 0, 0);

  if (mViewport)
  {
    // The destination must be the compositor's proposal EXACTLY - xdg_shell
    // validates the surface geometry against the configured state (weston kills
    // the connection on a 1 px mismatch, KWin letterboxes) - so it comes from
    // the pending configure, not from the buffer: the editor's integer rounding
    // loses that last pixel. A configure landing between the queue and this
    // flush cannot leak either: the pending proposal is what this buffer was
    // sized for. mLogical follows the commit, so the echo guard in
    // ToplevelResized() compares against the size actually on screen.
    int destWidth, destHeight;
    if (mPendingWidth > 0 && mPendingHeight > 0)
    {
      destWidth = mPendingWidth;
      destHeight = mPendingHeight;
    }
    else
    {
      destWidth = std::max(1, static_cast<int>(std::lround(static_cast<double>(mG->WindowWidth()) * mInitialScale)));
      destHeight = std::max(1, static_cast<int>(std::lround(static_cast<double>(mG->WindowHeight()) * mInitialScale)));
    }
    mPendingWidth = 0;
    mPendingHeight = 0;
    wp_viewport_set_destination(mViewport, destWidth, destHeight);
    mLogicalWidth = destWidth;
    mLogicalHeight = destHeight;

    static const bool kTestLog = getenv("VOLUM_WL_TEST_MAXIMIZE") || getenv("VOLUM_WL_TEST_RESIZE") ||
                                 getenv("VOLUM_WL_TEST_DRAG") || getenv("VOLUM_WL_TEST_CLOSE");
    if (kTestLog)
      fprintf(stderr, "[resize] platform buffer %d x %d, viewport destination %d x %d\n", bufferWidth,
              bufferHeight, destWidth, destHeight);
  }
  else if (mSessionScale > 1.f)
  {
    // Without a viewport the compositor derives the visible size from the
    // buffer itself: remember what this buffer means in logical pixels, so a
    // configure echoing it back is recognised as ours and not resized again.
    wl_surface_set_buffer_scale(mSurface, BufferScaleRounded(*this));
    mLogicalWidth = std::max(1, static_cast<int>(std::lround(bufferWidth / SessionRenderScale(*this))));
    mLogicalHeight = std::max(1, static_cast<int>(std::lround(bufferHeight / SessionRenderScale(*this))));
  }

  if (mToplevel && (mLogicalWidth != lockedWidth || mLogicalHeight != lockedHeight))
  {
    xdg_toplevel_set_min_size(mToplevel, mLogicalWidth, mLogicalHeight);
    xdg_toplevel_set_max_size(mToplevel, mLogicalWidth, mLogicalHeight);
  }
}

// MARK: - xdg_surface events

void WaylandEditor::XdgSurfaceConfigure(void* data, xdg_surface* surface, uint32_t serial)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);
  xdg_surface_ack_configure(surface, serial);
  self->mConfigured = true;
}

void WaylandEditor::ToplevelConfigure(void* data, xdg_toplevel* toplevel, int32_t width, int32_t height,
                                      wl_array* states)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);
  self->ToplevelResized(width, height);
}

void WaylandEditor::ToplevelResized(int width, int height)
{
  static const bool kTestLog = getenv("VOLUM_WL_TEST_MAXIMIZE") || getenv("VOLUM_WL_TEST_RESIZE") ||
                               getenv("VOLUM_WL_TEST_DRAG") || getenv("VOLUM_WL_TEST_CLOSE");
  if (kTestLog)
    fprintf(stderr, "[resize] ToplevelResized %d x %d (current logical %d x %d, session %.3f preferred %.3f screen %.3f draw %.3f)\n",
            width, height, mLogicalWidth, mLogicalHeight, mSessionScale, mPreferredScale,
            mG->GetScreenScale(), mG->GetDrawScale());

  if (width <= 0 || height <= 0)
    return; // a state change with no size attached; our size stands

  if (width == mLogicalWidth && height == mLogicalHeight)
    return;

  // mLogicalWidth/Height are not updated here: they track what was last
  // committed (PlatformResize() sets them from the buffer it resized), so both
  // the echo guard above and the ratio below compare against the size actually
  // on screen, and the flush lands the buffer on this proposal exactly.
  const float oldW = static_cast<float>(mLogicalWidth);
  const float oldH = static_cast<float>(mLogicalHeight);

  if (oldW <= 0.f || oldH <= 0.f)
    return; // nothing to scale from yet; the next configure will

  // VoLum: the compositor (or the user at the title bar) sized the window. Like the corner resizer in
  // Scale mode, the zoom is the ratio the window grew by - the smaller of the two axes - so the UI
  // follows the window instead of leaving design-size content floating in the enlarged frame. The
  // axis the ratio does not cover goes into the editor's size, the way the X11 layer absorbs the
  // aspect on a ConfigureNotify: the committed buffer then matches the proposal exactly, which the
  // compositor demands - a smaller buffer leaves the window it sized around it, black-filled.
  const float drawScale = mG->GetDrawScale();
  const float newScale =
    oldW > 0.f && oldH > 0.f
      ? drawScale * std::min(static_cast<float>(width) / oldW, static_cast<float>(height) / oldH)
      : 0.f; // no size of ours to ratio against yet

  if (newScale <= 0.f || std::fabs(newScale - drawScale) < 0.001f)
  {
    if (kTestLog)
      fprintf(stderr, "[resize] fallback Resize (newScale=%.4f drawScale=%.4f)\n", newScale, drawScale);
    // The first size-attached configure (before any size of ours exists), an aspect-only change, or
    // a scale clipped elsewhere: keep the draw scale and resize the editor to the window the way the
    // X11 layer pushes a ConfigureNotify, without asking the platform to resize the window again.
    // Surface-space pixels are the buffer divided by the session scale, so the editor size comes out
    // in the same units the X11 path computes.
    // The buffer the flush commits must still land on the proposal itself
    // (proposal x mSessionScale surface pixels), so the editor size divides the
    // proposal by the draw scale as well - dividing by the screen scale alone
    // leaves the buffer drawScale times too big, and the content shrunk to fit
    // inside a window the compositor sized for the proposal.
    const float surfaceW = static_cast<float>(width) * mSessionScale;
    const float surfaceH = static_cast<float>(height) * mSessionScale;
    const float editorUnitsPerSurfacePixel = mG->GetDrawScale() * mG->GetScreenScale();

    mPendingWidth = width;
    mPendingHeight = height;
    mG->Resize(static_cast<int>(surfaceW / editorUnitsPerSurfacePixel + 0.5f),
               static_cast<int>(surfaceH / editorUnitsPerSurfacePixel + 0.5f), mG->GetDrawScale(), false);
    return;
  }

  // Coalesced to the frame tick exactly like a corner-resizer drag, so the burst of configures that
  // comes with an interactive title-bar drag applies one paced resize per frame. The editor size is
  // the proposal divided by the zoom (editor units times draw scale times the plug-in scale are the
  // logical pixels), so the buffer the flush commits lands on the proposed size itself.
  const float pixelsPerEditor = newScale * mInitialScale;
  const int editorW = static_cast<int>(static_cast<float>(width) / pixelsPerEditor + 0.5f);
  const int editorH = static_cast<int>(static_cast<float>(height) / pixelsPerEditor + 0.5f);

  if (kTestLog)
    fprintf(stderr, "[resize] queue platform resize scale=%.4f (editor %d x %d)\n", newScale, editorW, editorH);
  mPendingWidth = width;
  mPendingHeight = height;
  mG->QueuePlatformResize(editorW, editorH, newScale);
}

void WaylandEditor::ToplevelClose(void* data, xdg_toplevel* toplevel)
{
  fprintf(stderr, "IGraphicsWayland: toplevel close requested by compositor\n");
  WaylandEditor* self = static_cast<WaylandEditor*>(data);
  self->mWindowClosed = true;
  self->mG->mUIThreadRun = false;
}

void WaylandEditor::ToplevelConfigureBounds(void* data, xdg_toplevel* toplevel, int32_t width, int32_t height)
{}

void WaylandEditor::ToplevelWmCapabilities(void* data, xdg_toplevel* toplevel, wl_array* capabilities)
{}

// MARK: - Seat and input devices

void WaylandEditor::SeatCapabilities(void* data, wl_seat* seat, uint32_t capabilities)
{
  static_cast<WaylandEditor*>(data)->mSeatCapabilities = capabilities;
}

void WaylandEditor::SeatName(void* data, wl_seat* seat, const char* name)
{
}

// MARK: - Mouse

IMouseMod WaylandEditor::CurrentMouseMod() const
{
  const bool shift = (mModDepressed & (1u << mModShiftIdx)) != 0;
  const bool ctrl = (mModDepressed & (1u << mModCtrlIdx)) != 0;
  const bool alt = (mModDepressed & (1u << mModAltIdx)) != 0;

  return IMouseMod(mButtonLeft, mButtonRight, shift, ctrl, alt);
}

IMouseInfo WaylandEditor::MouseInfoAt(float surfaceX, float surfaceY) const
{
  // Surface coordinates are logical pixels; one editor unit is
  // GetDrawScale() * mInitialScale of them, exactly as one editor unit is
  // GetTotalScale() real pixels on X11.
  const float unitsPerLogical = mG->GetDrawScale() * mInitialScale;

  IMouseInfo info;
  info.x = surfaceX / unitsPerLogical;
  info.y = surfaceY / unitsPerLogical;
  info.ms = CurrentMouseMod();

  return info;
}

void WaylandEditor::PointerEnter(void* data, wl_pointer* pointer, uint32_t serial, wl_surface* surface, wl_fixed_t sx,
                                 wl_fixed_t sy)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);
  self->mEnterSerial = serial;
  self->mPointerOnSurface = true;

  const IMouseInfo info = self->MouseInfoAt(wl_fixed_to_double(sx), wl_fixed_to_double(sy));
  self->mMouseX = info.x;
  self->mMouseY = info.y;
  self->ApplyCursor();
}

void WaylandEditor::PointerLeave(void* data, wl_pointer* pointer, uint32_t serial, wl_surface* surface)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);
  self->mPointerOnSurface = false;
  self->mButtonLeft = self->mButtonRight = self->mButtonMiddle = false;
  self->mG->OnMouseOut();
}

void WaylandEditor::PointerMotion(void* data, wl_pointer* pointer, uint32_t time, wl_fixed_t sx, wl_fixed_t sy)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);

  IMouseInfo info = self->MouseInfoAt(wl_fixed_to_double(sx), wl_fixed_to_double(sy));
  info.dX = info.x - self->mMouseX;
  info.dY = info.y - self->mMouseY;
  self->mMouseX = info.x;
  self->mMouseY = info.y;

  std::vector<IMouseInfo> list { info };
  self->mG->OnMouseDrag(list);
}

void WaylandEditor::HandlePointerButton(uint32_t serial, uint32_t time, uint32_t button, uint32_t state)
{
  mLastSerial = serial;

  const bool pressed = state == WL_POINTER_BUTTON_STATE_PRESSED;

  if (button == kBtnLeft)
    mButtonLeft = pressed;
  else if (button == kBtnRight)
    mButtonRight = pressed;
  else if (button == kBtnMiddle)
    mButtonMiddle = pressed;
  else
    return;

  IMouseInfo info;
  info.x = mMouseX;
  info.y = mMouseY;
  info.ms = CurrentMouseMod();

  // Manual double-click detection, the same rule the X11 layer applies: the
  // second press inside the interval and the distance, in logical pixels,
  // becomes OnMouseDblClick instead of a second OnMouseDown.
  const double logicalPerEditor = mG->GetDrawScale() * mInitialScale;
  const bool doubleClick = pressed && button == mLastClickButton
                        && static_cast<int>(time - mLastClickTime) <= kDoubleClickIntervalMS
                        && fabs((info.x - mLastClickX) * logicalPerEditor) <= kDoubleClickDistancePx
                        && fabs((info.y - mLastClickY) * logicalPerEditor) <= kDoubleClickDistancePx;

  mLastClickTime = time;
  mLastClickButton = button;
  mLastClickX = info.x;
  mLastClickY = info.y;

  if (pressed)
  {
    if (doubleClick)
    {
      mG->OnMouseDblClick(info.x, info.y, info.ms);
    }
    else
    {
      std::vector<IMouseInfo> list { info };
      mG->OnMouseDown(list);
    }
  }
  else
  {
    std::vector<IMouseInfo> list { info };
    mG->OnMouseUp(list);
  }
}

void WaylandEditor::PointerButton(void* data, wl_pointer* pointer, uint32_t serial, uint32_t time, uint32_t button,
                                  uint32_t state)
{
  static_cast<WaylandEditor*>(data)->HandlePointerButton(serial, time, button, state);
}

void WaylandEditor::FlushWheel()
{
  double delta = 0.0;

  // The discrete event, when the compositor sends one, is exact; otherwise the
  // accumulated axis value divided by the detent approximates the same thing.
  if (mWheelDiscrete != 0.0)
    delta = -mWheelDiscrete;
  else if (mWheelValue != 0.0)
    delta = -mWheelValue / kWheelDetent;

  mWheelValue = 0.0;
  mWheelDiscrete = 0.0;

  if (delta == 0.0)
    return;

  IMouseInfo info;
  info.x = mMouseX;
  info.y = mMouseY;
  info.ms = CurrentMouseMod();

  mG->OnMouseWheel(info.x, info.y, info.ms, static_cast<float>(delta));
}

void WaylandEditor::PointerAxis(void* data, wl_pointer* pointer, uint32_t time, uint32_t axis, wl_fixed_t value)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);

  if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL)
    return;

  self->mWheelValue += wl_fixed_to_double(value);

  if (!self->mPointerHasFrames)
    self->FlushWheel(); // pre-v5 seat: no frame event will batch it for us
}

void WaylandEditor::PointerFrame(void* data, wl_pointer* pointer)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);
  self->mPointerHasFrames = true;
  self->FlushWheel();
}

void WaylandEditor::PointerAxisSource(void* data, wl_pointer* pointer, uint32_t axisSource)
{
}

void WaylandEditor::PointerAxisStop(void* data, wl_pointer* pointer, uint32_t axis, uint32_t time)
{
}

void WaylandEditor::PointerAxisDiscrete(void* data, wl_pointer* pointer, uint32_t axis, int32_t discrete)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);

  if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL)
    return;

  self->mWheelDiscrete += static_cast<double>(discrete);
}

void WaylandEditor::GetMouseLocation(float& x, float& y) const
{
  // Wayland has no query for another client's pointer position; the last
  // position our own events reported is what we know.
  x = mMouseX;
  y = mMouseY;
}

void WaylandEditor::MoveMouseCursor(float x, float y)
{
  // No pointer warping on Wayland, by design.
}

// MARK: - Keyboard

void WaylandEditor::KeyboardKeymap(void* data, wl_keyboard* keyboard, uint32_t format, int32_t fd, uint32_t size)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);

  if (format != XKB_KEYMAP_FORMAT_TEXT_V1)
  {
    close(fd);
    return;
  }

  void* map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);

  if (map == MAP_FAILED)
    return;

  if (self->mXkbState)
  {
    xkb_state_unref(static_cast<xkb_state*>(self->mXkbState));
    self->mXkbState = nullptr;
  }

  if (self->mXkbKeymap)
  {
    xkb_keymap_unref(static_cast<xkb_keymap*>(self->mXkbKeymap));
    self->mXkbKeymap = nullptr;
  }

  self->mXkbKeymap = xkb_keymap_new_from_string(static_cast<xkb_context*>(self->mXkbContext),
                                                static_cast<const char*>(map), XKB_KEYMAP_FORMAT_TEXT_V1,
                                                XKB_KEYMAP_COMPILE_NO_FLAGS);
  munmap(map, size);

  if (!self->mXkbKeymap)
  {
    fprintf(stderr, "IGraphicsWayland: the compositor's keymap could not be parsed\n");
    return;
  }

  self->mXkbState = xkb_state_new(static_cast<xkb_keymap*>(self->mXkbKeymap));
  xkb_keymap* keymap = static_cast<xkb_keymap*>(self->mXkbKeymap);
  self->mModShiftIdx = static_cast<uint32_t>(XkbModIndex(keymap, "Shift", nullptr));
  self->mModCtrlIdx = static_cast<uint32_t>(XkbModIndex(keymap, "Control", nullptr));
  self->mModAltIdx = static_cast<uint32_t>(XkbModIndex(keymap, "Mod1", "Alt"));
}

void WaylandEditor::KeyboardEnter(void* data, wl_keyboard* keyboard, uint32_t serial, wl_surface* surface,
                                  wl_array* keys)
{
  static_cast<WaylandEditor*>(data)->mLastSerial = serial;
}

void WaylandEditor::KeyboardLeave(void* data, wl_keyboard* keyboard, uint32_t serial, wl_surface* surface)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);
  self->mButtonLeft = self->mButtonRight = self->mButtonMiddle = false;
}

void WaylandEditor::HandleKey(uint32_t keycode, uint32_t state)
{
  if (!mXkbState)
    return;

  if (state != WL_KEYBOARD_KEY_STATE_PRESSED && state != WL_KEYBOARD_KEY_STATE_RELEASED)
    return;

  const uint32_t code = keycode + 8; // evdev -> xkb keycode

  char utf8[8] = { 0 };
  xkb_state_key_get_utf8(static_cast<xkb_state*>(mXkbState), code, utf8, sizeof(utf8));
  utf8[4] = '\0'; // IKeyPress keeps five bytes

  const xkb_keysym_t keysym = xkb_state_key_get_one_sym(static_cast<xkb_state*>(mXkbState), code);

  const bool shift = (mModDepressed & (1u << mModShiftIdx)) != 0;
  const bool ctrl = (mModDepressed & (1u << mModCtrlIdx)) != 0;
  const bool alt = (mModDepressed & (1u << mModAltIdx)) != 0;

  IKeyPress key(utf8, XkbKeysymToVK(keysym), shift, ctrl, alt);

  if (state == WL_KEYBOARD_KEY_STATE_PRESSED)
    mG->OnKeyDown(mMouseX, mMouseY, key);
  else
    mG->OnKeyUp(mMouseX, mMouseY, key);
}

void WaylandEditor::KeyboardKey(void* data, wl_keyboard* keyboard, uint32_t serial, uint32_t time, uint32_t key,
                                uint32_t state)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);
  self->mLastSerial = serial;
  self->HandleKey(key, state);
}

void WaylandEditor::KeyboardModifiers(void* data, wl_keyboard* keyboard, uint32_t serial, uint32_t depressed,
                                      uint32_t latched, uint32_t locked, uint32_t group)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);
  self->mModDepressed = depressed;

  if (self->mXkbState)
    xkb_state_update_mask(static_cast<xkb_state*>(self->mXkbState), depressed, latched, locked, 0, 0, group);
}

void WaylandEditor::KeyboardRepeatInfo(void* data, wl_keyboard* keyboard, int32_t rate, int32_t delay)
{
  // The compositor repeats the keys itself; nothing to configure here.
}

// MARK: - Cursor

void WaylandEditor::EnsureBlankCursor()
{
  if (mBlankBuffer || !mShm)
    return;

  const int fd = memfd_create("volum-blank-cursor", MFD_CLOEXEC);

  if (fd < 0)
    return;

  if (ftruncate(fd, 4) != 0)
  {
    close(fd);
    return;
  }

  mBlankData = mmap(nullptr, 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

  if (mBlankData == MAP_FAILED)
  {
    mBlankData = nullptr;
    close(fd);
    return;
  }

  *static_cast<uint32_t*>(mBlankData) = 0; // fully transparent

  mBlankPool = wl_shm_create_pool(mShm, fd, 4);
  close(fd);

  if (!mBlankPool)
    return;

  mBlankBuffer = wl_shm_pool_create_buffer(mBlankPool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
}

void WaylandEditor::UpdateCursorTheme()
{
  const int scale = BufferScaleRounded(*this);

  if (mCursorTheme && mCursorThemeScale == scale)
    return;

  if (mCursorTheme)
  {
    wl_cursor_theme_destroy(static_cast<wl_cursor_theme*>(mCursorTheme));
    mCursorTheme = nullptr;
  }

  // A theme at the buffer scale gives sharp cursors on scaled desktops; a
  // missing theme (no cursor pack installed) is not an error, the compositor
  // default then stays.
  mCursorTheme = wl_cursor_theme_load(nullptr, 24 * scale, mShm);
  mCursorThemeScale = mCursorTheme ? scale : 0;
  ApplyCursor();
}

void WaylandEditor::SetCursorFromTheme(const char* name)
{
  if (!mPointer || !mCursorTheme || !name)
    return;

  wl_cursor* cursor = wl_cursor_theme_get_cursor(static_cast<wl_cursor_theme*>(mCursorTheme), name);

  if (!cursor || cursor->image_count == 0)
  {
    wl_pointer_set_cursor(mPointer, mEnterSerial, nullptr, 0, 0); // compositor default
    return;
  }

  wl_cursor_image* image = cursor->images[0];
  const int scale = mCursorThemeScale > 0 ? mCursorThemeScale : 1;

  if (!mCursorSurface)
    mCursorSurface = wl_compositor_create_surface(mCompositor);

  if (!mCursorSurface)
    return;

  wl_surface_attach(mCursorSurface, wl_cursor_image_get_buffer(image), 0, 0);
  wl_surface_set_buffer_scale(mCursorSurface, scale);
  wl_surface_damage_buffer(mCursorSurface, 0, 0, INT32_MAX, INT32_MAX);
  wl_surface_commit(mCursorSurface);
  wl_pointer_set_cursor(mPointer, mEnterSerial, mCursorSurface, image->hotspot_x / scale, image->hotspot_y / scale);
}

void WaylandEditor::ApplyCursor()
{
  if (!mPointer || !mPointerOnSurface)
    return;

  if (mCursorHidden)
  {
    EnsureBlankCursor();

    if (!mBlankBuffer)
      return;

    if (!mCursorSurface)
      mCursorSurface = wl_compositor_create_surface(mCompositor);

    if (!mCursorSurface)
      return;

    wl_surface_attach(mCursorSurface, mBlankBuffer, 0, 0);
    wl_surface_damage_buffer(mCursorSurface, 0, 0, 1, 1);
    wl_surface_commit(mCursorSurface);
    wl_pointer_set_cursor(mPointer, mEnterSerial, mCursorSurface, 0, 0);
  }
  else
    SetCursorFromTheme(CursorNameFor(mCursorType));
}

void WaylandEditor::HideMouseCursor(bool hide, bool lock)
{
  // lock has no Wayland equivalent: the pointer cannot be confined.
  mCursorHidden = hide;
  ApplyCursor();
}

ECursor WaylandEditor::SetMouseCursor(ECursor cursorType)
{
  const ECursor previous = mCursorType;
  mCursorType = cursorType;

  if (previous != cursorType)
    ApplyCursor();

  return previous;
}

// MARK: - Clipboard

void WaylandEditor::OwnSelection()
{
  if (!mDataDeviceManager || !mDataDevice)
    return;

  if (mDataSource)
  {
    wl_data_source_destroy(mDataSource);
    mDataSource = nullptr;
  }

  mDataSource = wl_data_device_manager_create_data_source(mDataDeviceManager);
  wl_data_source_add_listener(mDataSource, &kDataSourceListener, this);
  wl_data_source_offer(mDataSource, "text/plain;charset=utf-8");
  wl_data_source_offer(mDataSource, "text/plain");

  if (mLastSerial != 0)
    wl_data_device_set_selection(mDataDevice, mDataSource, mLastSerial);
}

bool WaylandEditor::SetTextInClipboard(const char* str)
{
  if (!mDisplay || !mDataDevice)
    return false;

  mClipText = str ? str : "";
  OwnSelection();
  return true;
}

bool WaylandEditor::GetTextFromClipboard(WDL_String& str)
{
  if (!mDisplay || !mSelectionOffer)
    return false;

  const char* mime = mOfferHasUtf8 ? "text/plain;charset=utf-8" : (mOfferHasPlain ? "text/plain" : nullptr);

  if (!mime)
    return false;

  int fds[2];

  if (pipe(fds) != 0)
    return false;

  // The offer's data arrives on the pipe directly from the owning client; one
  // flush gets it moving and no dispatch is needed to read it.
  wl_data_offer_receive(mSelectionOffer, mime, fds[1]);
  close(fds[1]);

  if (wl_display_flush(mDisplay) < 0)
  {
    close(fds[0]);
    return false;
  }

  std::string out;
  char buf[4096];

  for (;;)
  {
    struct pollfd pfd = { fds[0], POLLIN, 0 };
    int ret;

    do
      ret = poll(&pfd, 1, 1000);
    while (ret < 0 && errno == EINTR);

    if (ret <= 0)
      break;

    const ssize_t n = read(fds[0], buf, sizeof(buf));

    if (n <= 0)
      break;

    out.append(buf, static_cast<size_t>(n));
  }

  close(fds[0]);

  if (out.empty())
    return false;

  str.Set(out.c_str());
  return true;
}

// MARK: - Clipboard events

void WaylandEditor::DataOfferOffer(void* data, wl_data_offer* offer, const char* mimeType)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);

  if (!strcmp(mimeType, "text/plain;charset=utf-8"))
    self->mOfferHasUtf8 = true;
  else if (!strcmp(mimeType, "text/plain"))
    self->mOfferHasPlain = true;
}

void WaylandEditor::DataOfferSourceActions(void* data, wl_data_offer* offer, uint32_t sourceActions)
{
}

void WaylandEditor::DataOfferAction(void* data, wl_data_offer* offer, uint32_t dndAction)
{
}

void WaylandEditor::DataDeviceDataOffer(void* data, wl_data_device* device, wl_data_offer* offer)
{
  wl_data_offer_add_listener(offer, &kDataOfferListener, data);
}

void WaylandEditor::DataDeviceSelection(void* data, wl_data_device* device, wl_data_offer* offer)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);

  if (self->mSelectionOffer && self->mSelectionOffer != offer)
    wl_data_offer_destroy(self->mSelectionOffer);

  self->mSelectionOffer = offer;
  self->mOfferHasUtf8 = false;
  self->mOfferHasPlain = false;
}

void WaylandEditor::DataDeviceEnter(void* data, wl_data_device* device, uint32_t serial, wl_surface* surface,
                                    wl_fixed_t x, wl_fixed_t y, wl_data_offer* offer)
{
}

void WaylandEditor::DataDeviceLeave(void* data, wl_data_device* device)
{
}

void WaylandEditor::DataDeviceMotion(void* data, wl_data_device* device, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
}

void WaylandEditor::DataDeviceDrop(void* data, wl_data_device* device)
{
}

void WaylandEditor::DataSourceTarget(void* data, wl_data_source* source, const char* mimeType)
{
}

void WaylandEditor::DataSourceSend(void* data, wl_data_source* source, const char* mimeType, int32_t fd)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);
  const char* text = self->mClipText.c_str();
  size_t len = self->mClipText.size();

  while (len > 0)
  {
    const ssize_t n = write(fd, text, len);

    if (n <= 0)
    {
      if (errno == EINTR)
        continue;

      break;
    }

    text += n;
    len -= static_cast<size_t>(n);
  }

  close(fd);
}

void WaylandEditor::DataSourceCancelled(void* data, wl_data_source* source)
{
  WaylandEditor* self = static_cast<WaylandEditor*>(data);

  if (self->mDataSource == source)
    self->mDataSource = nullptr;

  wl_data_source_destroy(source);
}

void WaylandEditor::DataSourceDndDropPerformed(void* data, wl_data_source* source)
{}

void WaylandEditor::DataSourceDndFinished(void* data, wl_data_source* source)
{}

void WaylandEditor::DataSourceAction(void* data, wl_data_source* source, uint32_t dndAction)
{}

// MARK: - Frame timer

void WaylandEditor::OnDisplayTimer()
{
  if (!mEglContext || !mEglSurface || mWindowClosed)
    return;

  if (mG->mResizePending)
  {
    // A resize came while no GL context could be had: try the off-screen
    // surface again on a slow clock instead of once per frame.
    const unsigned long long now = NowMs();

    if (now >= mG->mNextResizeRetryMs)
    {
      mG->mNextResizeRetryMs = now + 250ULL;
      mG->DrawResize();
    }

    if (mG->mResizePending)
      return;
  }

  IRECTList rects;

  if (!mG->IsDirty(rects))
    return;

  if (!TakeGLContext())
    return;

  static const bool kSwapBeat = getenv("VOLUM_WL_TEST_HEARTBEAT") != nullptr;
  static int swaps = 0;
  const bool beatThisSwap = kSwapBeat && (++swaps % 50 == 0);

  if (beatThisSwap)
    fprintf(stderr, "[swap] swap %d begin\n", swaps);

  mG->Draw(rects);
  CaptureFrameIfNeeded();
  eglSwapBuffers(static_cast<EGLDisplay>(mEglDisplay), static_cast<EGLSurface>(mEglSurface));

  if (beatThisSwap)
    fprintf(stderr, "[swap] swap %d done\n", swaps);

  // The UI thread is this context's only owner: keep it current between frames
  // instead of paying an eglMakeCurrent pair for every swap. DestroyGLContext
  // releases it at teardown.
}

// Optional frame dump for the Linux test harness: VOLUM_LINUX_CAPTURE=/tmp/frame
// writes /tmp/frame.1.ppm, .2.ppm and .3.ppm. The back buffer is read here,
// before the swap, the same way the X11 layer does for GLX.
void WaylandEditor::CaptureFrameIfNeeded()
{
  static const char* prefix = getenv("VOLUM_LINUX_CAPTURE");
  static const int kFramesToGrab[3] = { 20, 60, 120 };
  static int nextGrab = 0;
  static int drawnFrames = 0;

  if (!prefix || !prefix[0] || nextGrab >= 3)
    return;

  if (++drawnFrames < kFramesToGrab[nextGrab])
    return;

  int w = 0, h = 0;
  eglQuerySurface(static_cast<EGLDisplay>(mEglDisplay), static_cast<EGLSurface>(mEglSurface), EGL_WIDTH, &w);
  eglQuerySurface(static_cast<EGLDisplay>(mEglDisplay), static_cast<EGLSurface>(mEglSurface), EGL_HEIGHT, &h);

  fprintf(stderr, "[capture] vue %d x %d, surface EGL %d x %d\n", mG->PixelWidth(), mG->PixelHeight(), w, h);

  if (w <= 0 || h <= 0)
    return;

  std::vector<unsigned char> pixels(static_cast<size_t>(w) * static_cast<size_t>(h) * 4, 0);

  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());

  char path[512];
  snprintf(path, sizeof(path), "%s.%d.ppm", prefix, nextGrab + 1);

  if (FILE* f = fopen(path, "wb"))
  {
    fprintf(f, "P6\n%d %d\n255\n", w, h);

    std::vector<unsigned char> row(static_cast<size_t>(w) * 3);

    for (int y = h - 1; y >= 0; --y) // OpenGL's origin is bottom left, a PPM's is top left
    {
      const unsigned char* src = &pixels[static_cast<size_t>(y) * static_cast<size_t>(w) * 4];

      for (int x = 0; x < w; ++x)
      {
        row[static_cast<size_t>(x) * 3 + 0] = src[static_cast<size_t>(x) * 4 + 0];
        row[static_cast<size_t>(x) * 3 + 1] = src[static_cast<size_t>(x) * 4 + 1];
        row[static_cast<size_t>(x) * 3 + 2] = src[static_cast<size_t>(x) * 4 + 2];
      }

      fwrite(row.data(), 1, row.size(), f);
    }

    fclose(f);
    fprintf(stderr, "[capture] %s ecrite (%d x %d)\n", path, w, h);
  }
  else
    fprintf(stderr, "[capture] impossible d'ecrire %s\n", path);

  ++nextGrab;
}

END_IGRAPHICS_NAMESPACE
END_IPLUG_NAMESPACE
