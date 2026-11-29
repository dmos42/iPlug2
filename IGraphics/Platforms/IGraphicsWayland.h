/*
 ==============================================================================

 This file is part of the iPlug 2 library. Copyright (C) the iPlug 2 developers.

 See LICENSE.txt for  more info.

 ==============================================================================
*/

/**
 * @file
 * @brief IGraphics platform layer for Linux: native Wayland (xdg-shell + EGL).
 *
 * VoLum Linux port. This is the second platform layer issue #12 called for, and
 * it starts where a Wayland consumer exists today: the stand-alone. A plug-in
 * editor is opened with no parent only by a host that has no window to embed it
 * in - on Linux that is `volum-app`, and no DAW host is a native Wayland client
 * yet. The dispatch rule in IGraphicsLinux::OpenWindow is therefore: a parent
 * pointer means a host container and the X11/XEmbed path, whatever the session
 * is; no parent plus a Wayland session (`WAYLAND_DISPLAY`, or
 * `VOLUM_BACKEND=wayland` to force the attempt) means this layer; everything
 * else stays X11, and a Wayland failure falls back to X11 (XWayland) rather
 * than leaving the user with no window.
 *
 * The window-system work lives in WaylandEditor below; the public IGraphics
 * surface stays IGraphicsLinux (the class plug-in sources already see), whose
 * methods dispatch to it while mWayland is set. The thread, the task queue and
 * the idle-timer dispatcher stay IGraphicsLinux members: both layers share the
 * one-thread-per-window rule and the OnUIOpen sequencing, so they share the
 * plumbing too. Protocol headers under `wayland/` are generated once by
 * `wayland-scanner` and committed, so the build needs no scanner and no
 * wayland-protocols install.
 *
 * Every wl_* object is created and used on the UI thread - the thread that
 * connects and runs UIRoop - which is also the thread that owns the EGL
 * context. libwayland binds proxies to their creating thread; crossing that
 * line is undefined, so Connect(), the event pump and Disconnect() all live on
 * one side of it, and the clipboard hands requests over the shared task queue
 * the way the X11 layer does with its scratch window.
 */

#pragma once

#include <atomic>
#include <string>

#include "IGraphicsLinux.h"

#include <wayland-client.h>
#include <wayland-client-protocol.h>
#include <wayland-egl.h>

#include "wayland/xdg-shell-client-protocol.h"
#include "wayland/viewporter-client-protocol.h"
#include "wayland/fractional-scale-unstable-v1-client-protocol.h"
#include "wayland/xdg-decoration-unstable-v1-client-protocol.h"

BEGIN_IPLUG_NAMESPACE
BEGIN_IGRAPHICS_NAMESPACE

class IGraphicsLinux;

/** The native Wayland window behind an IGraphicsLinux opened with no parent.
 * One instance per editor window, owned by IGraphicsLinux::mWayland. */
class WaylandEditor
{
public:
  explicit WaylandEditor(IGraphicsLinux* pGraphics);
  ~WaylandEditor();

  WaylandEditor(const WaylandEditor&) = delete;
  WaylandEditor& operator=(const WaylandEditor&) = delete;

  /** Whether this editor open should be a Wayland window. */
  static bool ShouldUseWayland(void* pParent);
  /** Cheap caller-thread probe: does a Wayland session exist to connect to? */
  static bool SessionExists();

  /** The UI thread body: connect, build the window, pump until closed, tear
   * down. Returns false when the session could not be reached - the caller
   * then falls back to X11. */
  bool UIRoop();

  // Delegated IGraphics surface, called from IGraphicsLinux methods.
  void PlatformResize(bool parentHasResized);
  bool TakeGLContext();
  void DeactivateGLContext();
  void DestroyGLContext();
  void OnDisplayTimer();
  void GetMouseLocation(float& x, float& y) const;
  void HideMouseCursor(bool hide, bool lock);
  void MoveMouseCursor(float x, float y);
  ECursor SetMouseCursor(ECursor cursorType);
  bool GetTextFromClipboard(WDL_String& str);
  bool SetTextInClipboard(const char* str);
  void CaptureFrameIfNeeded();

  /** The compositor closed the window (title bar close button). */
  bool WindowClosed() const { return mWindowClosed; }
  /** The UI thread finished connecting and the surface is live. */
  bool Ready() const { return mReady; }
  /** Connecting failed; the caller falls back to X11. */
  bool ConnectFailed() const { return mConnectFailed; }

public:
  // MARK: wayland callbacks (all static thunks onto `data`; public because the
  // file-local listener tables reference them)
  static void RegistryGlobal(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version);
  static void RegistryRemove(void* data, wl_registry* registry, uint32_t name);
  static void WmBasePing(void* data, xdg_wm_base* wmBase, uint32_t serial);
  static void XdgSurfaceConfigure(void* data, xdg_surface* surface, uint32_t serial);
  static void ToplevelConfigure(void* data, xdg_toplevel* toplevel, int32_t width, int32_t height, wl_array* states);
  static void ToplevelClose(void* data, xdg_toplevel* toplevel);
  static void ToplevelConfigureBounds(void* data, xdg_toplevel* toplevel, int32_t width, int32_t height);
  static void ToplevelWmCapabilities(void* data, xdg_toplevel* toplevel, wl_array* capabilities);
  static void SeatCapabilities(void* data, wl_seat* seat, uint32_t capabilities);
  static void SeatName(void* data, wl_seat* seat, const char* name);
  static void OutputGeometry(void* data, wl_output* output, int32_t x, int32_t y, int32_t physicalWidth,
                             int32_t physicalHeight, int32_t subpixel, const char* make, const char* model,
                             int32_t transform);
  static void OutputMode(void* data, wl_output* output, uint32_t flags, int32_t width, int32_t height, int32_t refresh);
  static void OutputDone(void* data, wl_output* output);
  static void OutputScale(void* data, wl_output* output, int32_t factor);
  static void OutputName(void* data, wl_output* output, const char* name);
  static void OutputDescription(void* data, wl_output* output, const char* description);
  static void FractionalPreferredScale(void* data, wp_fractional_scale_v1* fractional, uint32_t scale120);
  static void PointerEnter(void* data, wl_pointer* pointer, uint32_t serial, wl_surface* surface, wl_fixed_t sx,
                           wl_fixed_t sy);
  static void PointerLeave(void* data, wl_pointer* pointer, uint32_t serial, wl_surface* surface);
  static void PointerMotion(void* data, wl_pointer* pointer, uint32_t time, wl_fixed_t sx, wl_fixed_t sy);
  static void PointerButton(void* data, wl_pointer* pointer, uint32_t serial, uint32_t time, uint32_t button,
                            uint32_t state);
  static void PointerAxis(void* data, wl_pointer* pointer, uint32_t time, uint32_t axis, wl_fixed_t value);
  static void PointerFrame(void* data, wl_pointer* pointer);
  static void PointerAxisSource(void* data, wl_pointer* pointer, uint32_t axisSource);
  static void PointerAxisStop(void* data, wl_pointer* pointer, uint32_t axis, uint32_t time);
  static void PointerAxisDiscrete(void* data, wl_pointer* pointer, uint32_t axis, int32_t discrete);
  static void KeyboardKeymap(void* data, wl_keyboard* keyboard, uint32_t format, int32_t fd, uint32_t size);
  static void KeyboardEnter(void* data, wl_keyboard* keyboard, uint32_t serial, wl_surface* surface, wl_array* keys);
  static void KeyboardLeave(void* data, wl_keyboard* keyboard, uint32_t serial, wl_surface* surface);
  static void KeyboardKey(void* data, wl_keyboard* keyboard, uint32_t serial, uint32_t time, uint32_t key, uint32_t state);
  static void KeyboardModifiers(void* data, wl_keyboard* keyboard, uint32_t serial, uint32_t depressed,
                                uint32_t latched, uint32_t locked, uint32_t group);
  static void KeyboardRepeatInfo(void* data, wl_keyboard* keyboard, int32_t rate, int32_t delay);
  static void DataOfferOffer(void* data, wl_data_offer* offer, const char* mimeType);
  static void DataOfferSourceActions(void* data, wl_data_offer* offer, uint32_t sourceActions);
  static void DataOfferAction(void* data, wl_data_offer* offer, uint32_t dndAction);
  static void DataDeviceDataOffer(void* data, wl_data_device* device, wl_data_offer* offer);
  static void DataDeviceEnter(void* data, wl_data_device* device, uint32_t serial, wl_surface* surface, wl_fixed_t x,
                              wl_fixed_t y, wl_data_offer* offer);
  static void DataDeviceLeave(void* data, wl_data_device* device);
  static void DataDeviceMotion(void* data, wl_data_device* device, uint32_t time, wl_fixed_t x, wl_fixed_t y);
  static void DataDeviceDrop(void* data, wl_data_device* device);
  static void DataDeviceSelection(void* data, wl_data_device* device, wl_data_offer* offer);
  static void DataSourceTarget(void* data, wl_data_source* source, const char* mimeType);
  static void DataSourceSend(void* data, wl_data_source* source, const char* mimeType, int32_t fd);
  static void DataSourceCancelled(void* data, wl_data_source* source);
  static void DataSourceDndDropPerformed(void* data, wl_data_source* source);
  static void DataSourceDndFinished(void* data, wl_data_source* source);
  static void DataSourceAction(void* data, wl_data_source* source, uint32_t dndAction);

private:
  // MARK: implementation, UI thread only
  static double SessionRenderScale(const WaylandEditor& self);
  static int BufferScaleRounded(const WaylandEditor& self);
  bool Connect();
  void Disconnect();
  void PumpEvents(int timeoutMs);
  void ApplyScale(float sessionScale);
  void ToplevelResized(int width, int height);
  void FlushWheel();
  void HandleKey(uint32_t keycode, uint32_t state);
  void HandlePointerButton(uint32_t serial, uint32_t time, uint32_t button, uint32_t state);
  IMouseInfo MouseInfoAt(float surfaceX, float surfaceY) const;
  void UpdateCursorTheme();
  void SetCursorFromTheme(const char* name);
  void EnsureBlankCursor();
  void ApplyCursor();
  void OwnSelection();
  IMouseMod CurrentMouseMod() const;

  IGraphicsLinux* mG = nullptr;

  // Session globals (UI thread only)
  wl_display* mDisplay = nullptr;
  wl_registry* mRegistry = nullptr;
  wl_compositor* mCompositor = nullptr;
  wl_shm* mShm = nullptr;
  wl_seat* mSeat = nullptr;
  wl_output* mOutput = nullptr;
  wl_data_device_manager* mDataDeviceManager = nullptr;
  xdg_wm_base* mWmBase = nullptr;
  wp_viewporter* mViewporter = nullptr;
  wp_fractional_scale_manager_v1* mFractionalManager = nullptr;
  zxdg_decoration_manager_v1* mDecorationManager = nullptr;

  // Window
  wl_surface* mSurface = nullptr;
  xdg_surface* mXdgSurface = nullptr;
  xdg_toplevel* mToplevel = nullptr;
  zxdg_toplevel_decoration_v1* mDecoration = nullptr;
  wp_viewport* mViewport = nullptr;
  wp_fractional_scale_v1* mFractional = nullptr;

  // EGL / GL
  wl_egl_window* mEglWindow = nullptr;
  void* mEglDisplay = nullptr; // EGLDisplay
  void* mEglConfig = nullptr;  // EGLConfig
  void* mEglContext = nullptr; // EGLContext
  void* mEglSurface = nullptr; // EGLSurface
  bool mGLCurrent = false;

  // Input
  wl_pointer* mPointer = nullptr;
  wl_keyboard* mKeyboard = nullptr;
  bool mPointerHasFrames = false;
  uint32_t mSeatCapabilities = 0;
  uint32_t mEnterSerial = 0;       // serial of the last pointer/keyboard enter
  bool mPointerOnSurface = false;
  void* mXkbContext = nullptr; // xkb_context*
  void* mXkbKeymap = nullptr;  // xkb_keymap*
  void* mXkbState = nullptr;   // xkb_state*
  uint32_t mModShiftIdx = 0, mModCtrlIdx = 0, mModAltIdx = 0;
  uint32_t mModDepressed = 0;
  bool mButtonLeft = false, mButtonRight = false, mButtonMiddle = false;

  // Wheel, accumulated between frame events (a detent is 10 axis units; the
  // discrete event, when the compositor sends one, is exact).
  double mWheelValue = 0.0, mWheelDiscrete = 0.0;
  uint32_t mAxisSource = 0;

  // Cursor
  void* mCursorTheme = nullptr; // wl_cursor_theme*
  wl_surface* mCursorSurface = nullptr;
  wl_buffer* mCursorBuffer = nullptr; // the themed image's buffer, owned by the theme
  int mCursorHotspotX = 0, mCursorHotspotY = 0;
  int mCursorThemeScale = 0;
  wl_shm_pool* mBlankPool = nullptr;   // the 1x1 transparent buffer a hidden cursor shows
  wl_buffer* mBlankBuffer = nullptr;
  void* mBlankData = nullptr;
  ECursor mCursorType = ECursor::ARROW;
  bool mCursorHidden = false;

  // Clipboard
  wl_data_device* mDataDevice = nullptr;
  wl_data_source* mDataSource = nullptr;
  wl_data_offer* mSelectionOffer = nullptr;
  std::string mClipText;
  std::string mOfferMimes;
  bool mOfferHasUtf8 = false;
  bool mOfferHasPlain = false;
  uint32_t mLastSerial = 0;

  // Geometry and scale
  float mOutputScale = 0.f;        // wl_output's integer scale, 0 until one arrives
  double mPreferredScale = 0.0;    // fractional-scale-v1's answer, 0 until one arrives
  float mSessionScale = 1.f;       // what the session says now
  float mInitialScale = 1.f;       // the plug-in scale at construction; kept absolute across updates
  int mLogicalWidth = 0, mLogicalHeight = 0;
  int mPendingWidth = 0, mPendingHeight = 0; // newest configure, exact, until its buffer commits
  bool mConfigured = false;
  bool mWindowClosed = false;

  // Double-click detection, the same rule the X11 layer applies.
  uint32_t mLastClickTime = 0;
  uint32_t mLastClickButton = 0;
  double mLastClickX = 0.0, mLastClickY = 0.0;

  // Mouse position in control space, the way the X11 layer keeps it.
  mutable float mMouseX = 0.f;
  mutable float mMouseY = 0.f;

  std::atomic<bool> mReady { false };
  std::atomic<bool> mConnectFailed { false };

  friend class IGraphicsLinux;
};

END_IGRAPHICS_NAMESPACE
END_IPLUG_NAMESPACE
