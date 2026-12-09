/*
 ==============================================================================

 This file is part of the iPlug 2 library. Copyright (C) the iPlug 2 developers.

 See LICENSE.txt for  more info.

 ==============================================================================
*/

/**
 * @file
 * @brief Linux (X11 / GLX / NanoVG) implementation of the IGraphics platform layer.
 *
 * Everything Xlib-related lives in this translation unit; the header keeps the
 * X11 types opaque so plug-in sources never see <X11/Xlib.h>.
 */

#include "IGraphicsLinux.h"

#include "IGraphicsLinuxXSettings.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>

#include <unistd.h>
#include <sys/resource.h>
#include <sys/wait.h>

#ifdef VOLUM_HAVE_PORTAL
#include "IGraphicsLinuxPortal.h"
#endif

#include "IPopupMenuControl.h"
#include "IPlugTimer.h"

#if defined IGRAPHICS_LINUX_WAYLAND
#include "IGraphicsWayland.h"
#endif

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include <GL/glx.h>
#include <GL/glxext.h>

BEGIN_IPLUG_NAMESPACE
BEGIN_IGRAPHICS_NAMESPACE

namespace {

// MARK: - XEmbed protocol constants (Xlib does not ship these)

constexpr long kXEmbedVersion = 0;
constexpr long kXEmbedEmbeddedNotify = 0;
constexpr long kXEmbedWindowActivate = 1;
constexpr long kXEmbedRequestFocus = 3;
constexpr long kXEmbedFocusIn = 4;
constexpr long kXEmbedFocusOut = 5;
constexpr long kXEmbedInfoSupportsXEmbed = 1L << 0;
constexpr long kXEmbedInfoHandlesFocus = 1L << 1;


// Atoms are interned per Display and cached: a plain function-local static would
// bind the name to whichever Display opened first, and a second Display (tests
// open and close several; a host can too) would then read a foreign handle.
inline Atom InternAtomCached(Display* dpy, const char* name)
{
  static std::mutex mutex;
  static std::map<std::pair<Display*, std::string>, Atom> cache;
  std::lock_guard<std::mutex> lock(mutex);
  const auto key = std::make_pair(dpy, std::string(name));
  const auto it = cache.find(key);
  if (it != cache.end())
    return it->second;
  const Atom atom = XInternAtom(dpy, name, False);
  cache.emplace(key, atom);
  return atom;
}

constexpr int kDoubleClickIntervalMS = 400;
constexpr int kDoubleClickDistancePx = 6;

// iPlug 2 carries a Windows-style virtual key code in IKeyPress::VK on every platform
// (see IGraphicsWin / IGraphicsWeb), so keysyms are translated to that table here.
int KeysymToVK(KeySym keysym)
{
  switch (keysym)
  {
    case XK_Shift_L: case XK_Shift_R: return 16;
    case XK_Control_L: case XK_Control_R: return 17;
    case XK_Alt_L: case XK_Alt_R: case XK_Menu: return 18;
    case XK_BackSpace: return 8;
    case XK_Tab: return 9;
    case XK_Clear: return 12;
    case XK_Return: case XK_KP_Enter: return 13;
    case XK_Pause: return 19;
    case XK_Caps_Lock: return 20;
    case XK_Escape: return 27;
    case XK_space: return 32;
    case XK_Prior: return 33;
    case XK_Next: return 34;
    case XK_End: return 35;
    case XK_Home: return 36;
    case XK_Left: return 37;
    case XK_Up: return 38;
    case XK_Right: return 39;
    case XK_Down: return 40;
    case XK_Select: return 41;
    case XK_Print: return 42;
    case XK_Execute: return 43;
    case XK_Insert: return 45;
    case XK_Delete: return 46;
    case XK_Help: return 47;
    case XK_Num_Lock: return 144;
    case XK_Scroll_Lock: return 145;
    case XK_KP_Multiply: return 106;
    case XK_KP_Add: return 107;
    case XK_KP_Subtract: return 109;
    case XK_KP_Decimal: return 110;
    case XK_KP_Divide: return 111;
    default:
      break;
  }

  if (keysym >= XK_F1 && keysym <= XK_F12)
    return 112 + static_cast<int>(keysym - XK_F1);

  if (keysym >= XK_KP_0 && keysym <= XK_KP_9)
    return 96 + static_cast<int>(keysym - XK_KP_0);

  if (keysym >= XK_a && keysym <= XK_z)
    return toupper(static_cast<int>(keysym));

  if ((keysym >= XK_A && keysym <= XK_Z) || (keysym >= XK_0 && keysym <= XK_9))
    return static_cast<int>(keysym);

  return 0;
}

// Locate a truetype/openetype file for a system family name without pulling in
// fontconfig. Plug-ins normally ship their fonts, which go through the file path
// overload of LoadPlatformFont instead, so this is a convenience for system faces.
bool FindSystemFontFile(const char* fontName, ETextStyle style, WDL_String& result)
{
  static const char* kRoots[] = { "/usr/share/fonts", "/usr/local/share/fonts", "~/.fonts", "~/.local/share/fonts" };

  WDL_String familyLower(fontName);
  for (int i = 0; i < familyLower.GetLength(); i++)
    familyLower.Get()[i] = static_cast<char>(tolower(static_cast<int>(familyLower.Get()[i])));

  const char* styleHint = style == ETextStyle::Bold ? "bold" : style == ETextStyle::Italic ? "italic" : "";

  for (const char* rootCStr : kRoots)
  {
    WDL_String root(rootCStr);
    if (root.Get()[0] == '~')
    {
      const char* home = getenv("HOME");
      if (!home || !*home)
        continue;
      root.SetFormatted(strlen(home) + root.GetLength(), "%s%s", home, root.Get() + 1);
    }

    WDL_String cmd;
    cmd.SetFormatted(1024, "find \"%s\" \\( -iname \"*%s*%s*.ttf\" -o -iname \"*%s*%s*.otf\" \\) 2>/dev/null | head -n 1",
                     root.Get(), familyLower.Get(), styleHint, familyLower.Get(), styleHint);

    FILE* pipe = popen(cmd.Get(), "r");
    if (!pipe)
      continue;

    char line[1024] = { 0 };
    const bool found = fgets(line, sizeof(line), pipe) && line[0];
    pclose(pipe);

    if (!found)
      continue;

    size_t len = strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
      line[--len] = '\0';

    if (len)
    {
      result.Set(line);
      return true;
    }
  }

  return false;
}

bool SpawnProcess(const char* program, const char* arg)
{
  const pid_t pid = fork();

  if (pid < 0)
    return false;

  if (pid == 0)
  {
    execlp(program, program, arg, static_cast<char*>(nullptr));
    _exit(127);
  }

  int status = 0;
  waitpid(pid, &status, 0);

  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// MARK: - Screen scale (HiDPI / fractional scaling through XWayland)

constexpr float kDefaultXftDpi = 96.f;

float ScaleFromDpi(float dpi)
{
  if (!(dpi > 0.f))
    return 1.f;

  return std::clamp(dpi / kDefaultXftDpi, 1.0f, 4.0f);
}

// The desktop publishes its scale as XSETTINGS' Xft.dpi on the root window (GDK's rule).
// Returns 0 when there is no XSETTINGS manager: plain X11 setups usually have none, and
// their scale is 1.
float ReadXSettingsScale(Display* dpy, int screen)
{
  const Atom atom = XInternAtom(dpy, "_XSETTINGS_SETTINGS", True);

  if (atom == None)
    return 0.f;

  Atom actualType = None;
  int actualFormat = 0;
  unsigned long nItems = 0, bytesAfter = 0;
  unsigned char* prop = nullptr;

  if (XGetWindowProperty(dpy, RootWindow(dpy, screen), atom, 0, 8192, False, atom, &actualType, &actualFormat,
                         &nItems, &bytesAfter, &prop) != Success || !prop)
    return 0.f;

  float scale = 0.f;

  // nItems counts items of actualFormat bits, and the property is format 8, so bytes.
  if (actualFormat == 8)
  {
    const int dpi = XSettings::ParseXftDpi(prop, nItems);

    // Only a plausible dpi: a desynced parse must not pick a random integer as a scale.
    if (dpi >= 48 && dpi <= 768)
      scale = ScaleFromDpi(static_cast<float>(dpi));
  }

  XFree(prop);
  return scale;
}

// The scale the editor should render at, in decreasing order of authority: a test or
// user override, the desktop's XSETTINGS, and finally X resources (what `xrdb` set).
float DetectedScreenScale(Display* dpy, int screen)
{
  if (const char* forced = getenv("VOLUM_SCREEN_SCALE"))
  {
    char* end = nullptr;
    const float value = strtof(forced, &end);

    if (end != forced && *end == '\0' && value >= 0.5f && value <= 8.f)
      return value;
  }

  float scale = ReadXSettingsScale(dpy, screen);

  if (scale <= 0.f)
  {
    if (const char* resource = XGetDefault(dpy, "Xft", "dpi"))
    {
      char* end = nullptr;
      const float dpi = strtof(resource, &end);

      if (end != resource && dpi >= 48.f && dpi <= 768.f)
        scale = ScaleFromDpi(dpi);
    }
  }

  return scale > 0.f ? scale : 1.f;
}

} // namespace

// MARK: - Life cycle

IGraphicsLinux::IGraphicsLinux(IGEditorDelegate& dlg, int w, int h, int fps, float scale)
: IGRAPHICS_DRAW_CLASS(dlg, w, h, fps, scale)
{
  DBGMSG("IGraphics Linux (X11 + GLX) @ %i FPS\n", fps);
  mFPS = fps > 0 ? fps : 60;
}

IGraphicsLinux::~IGraphicsLinux()
{
  CloseWindow();

  if (mColormap && mDisplay)
  {
    XFreeColormap(static_cast<Display*>(mDisplay), static_cast<Colormap>(mColormap));
    mColormap = 0;
  }

  if (mDisplay)
  {
    XCloseDisplay(static_cast<Display*>(mDisplay));
    mDisplay = nullptr;
  }
}

// MARK: - Sizing

int IGraphicsLinux::PixelWidth() const
{
  return static_cast<int>(WindowWidth() * GetPlatformWindowScale());
}

int IGraphicsLinux::PixelHeight() const
{
  return static_cast<int>(WindowHeight() * GetPlatformWindowScale());
}

// MARK: - Visual / GLX context

bool IGraphicsLinux::ChooseVisual()
{
  Display* dpy = static_cast<Display*>(mDisplay);

  static int attribs[] = {
    GLX_X_RENDERABLE, True,
    GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
    GLX_RENDER_TYPE, GLX_RGBA_BIT,
    GLX_X_VISUAL_TYPE, GLX_TRUE_COLOR,
    GLX_RED_SIZE, 8,
    GLX_GREEN_SIZE, 8,
    GLX_BLUE_SIZE, 8,
    GLX_ALPHA_SIZE, 8,
    GLX_DOUBLEBUFFER, True,
    GLX_STENCIL_SIZE, 8,
    // Sans echantillonnage multiple : relire le tampon arriere d'une surface multisamplee
    // renvoie des donnees incoherentes, et NanoVG dessine deja avec un lissage vectoriel.
    GLX_SAMPLE_BUFFERS, 0,
    GLX_SAMPLES, 0,
    None
  };

  int nConfigs = 0;
  GLXFBConfig* configs = glXChooseFBConfig(dpy, mScreen, attribs, &nConfigs);

  // Software renderers and some host containers have no stencil buffer; the NanoVG GL2
  // back end only uses it for NVG_STENCIL_STROKES.
  if (!configs || nConfigs == 0)
  {
    if (configs)
      XFree(configs);

    for (int i = 0; attribs[i] != None; i++)
      if (attribs[i] == GLX_STENCIL_SIZE)
        attribs[i + 1] = 0;

    configs = glXChooseFBConfig(dpy, mScreen, attribs, &nConfigs);
  }

  if (!configs || nConfigs == 0)
  {
    if (configs)
      XFree(configs);

    DBGMSG("IGraphicsLinux: no GLX framebuffer config is available\n");
    return false;
  }

  // glXChooseFBConfig ne promet pas l'ordre : prendre expressement une config sans
  // echantillonnage multiple plutot que la premiere de la liste.
  int chosen = 0;

  for (int i = 0; i < nConfigs; ++i)
  {
    int smp = 0, buf = 0;

    glXGetFBConfigAttrib(dpy, configs[i], GLX_SAMPLES, &smp);
    glXGetFBConfigAttrib(dpy, configs[i], GLX_SAMPLE_BUFFERS, &buf);

    if (smp <= 1 && buf == 0)
    {
      chosen = i;
      break;
    }
  }

  mGLXFBConfig = static_cast<void*>(configs[chosen]);

  XVisualInfo* vi = glXGetVisualFromFBConfig(dpy, static_cast<GLXFBConfig>(mGLXFBConfig));
  XFree(configs);

  if (!vi)
  {
    DBGMSG("IGraphicsLinux: the selected GLX config has no visual\n");
    return false;
  }

  mDepth = vi->depth;
  mColormap = static_cast<unsigned long>(XCreateColormap(dpy, mParentWindow ? mParentWindow : mRootWindow, vi->visual, AllocNone));
  XFree(vi);

  return mColormap != 0;
}

void IGraphicsLinux::CreateGLContext()
{
  Display* dpy = static_cast<Display*>(mDisplay);
  if (!dpy || !mXWindow || !mGLXFBConfig || mGLXContext)
    return;

  // Ask for an explicit GL 2.1 compatibility context when GLX_ARB_create_context is
  // available: that is the profile VoLum requests on Windows.
  PFNGLXCREATECONTEXTATTRIBSARBPROC createAttribs = reinterpret_cast<PFNGLXCREATECONTEXTATTRIBSARBPROC>(
      glXGetProcAddressARB(reinterpret_cast<const GLubyte*>("glXCreateContextAttribsARB")));

  GLXContext ctx = nullptr;

  if (createAttribs)
  {
    int attribs[] = { GLX_CONTEXT_MAJOR_VERSION_ARB, 2, GLX_CONTEXT_MINOR_VERSION_ARB, 1,
                      GLX_CONTEXT_PROFILE_MASK_ARB, GLX_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB, None };
    ctx = createAttribs(dpy, static_cast<GLXFBConfig>(mGLXFBConfig), nullptr, True, attribs);

    if (!ctx)
    {
      // Some servers only hand out a context when no version is requested at all.
      ctx = createAttribs(dpy, static_cast<GLXFBConfig>(mGLXFBConfig), nullptr, True, nullptr);
    }
  }

  if (!ctx)
    ctx = glXCreateNewContext(dpy, static_cast<GLXFBConfig>(mGLXFBConfig), GLX_RGBA_TYPE, None, True);

  if (!ctx)
  {
    DBGMSG("IGraphicsLinux: could not create a GLX context\n");
    return;
  }

  if (!glXMakeCurrent(dpy, static_cast<GLXDrawable>(mXWindow), ctx))
  {
    DBGMSG("IGraphicsLinux: glXMakeCurrent failed\n");
    glXDestroyContext(dpy, ctx);
    return;
  }

  mGLXContext = static_cast<void*>(ctx);
  mGLCurrent = true;
}

void IGraphicsLinux::DestroyGLContext()
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
  {
    mWayland->DestroyGLContext();
    return;
  }
#endif

  Display* dpy = static_cast<Display*>(mDisplay);
  if (!dpy)
    return;

  if (mGLXContext)
  {
    glXMakeCurrent(dpy, None, nullptr);
    glXDestroyContext(dpy, static_cast<GLXContext>(mGLXContext));
    mGLXContext = nullptr;
  }

  mGLCurrent = false;
}

void IGraphicsLinux::ActivateGLContext()
{
  TakeGLContext();
}

bool IGraphicsLinux::TakeGLContext()
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
    return mWayland->TakeGLContext();
#endif

  Display* dpy = static_cast<Display*>(mDisplay);
  if (!dpy || !mGLXContext || !mXWindow)
    return false;

  if (mGLCurrent)
    return true;

  if (!glXMakeCurrent(dpy, static_cast<GLXDrawable>(mXWindow), static_cast<GLXContext>(mGLXContext)))
  {
    // glXMakeCurrent says why in the X error handler below; here the only safe answer is to
    // refuse the context. Issuing GL anyway means running against no context at all: the
    // driver drops most calls, returns 0 from queries such as glCheckFramebufferStatus(), and
    // a plug-in that goes on drawing then dies inside a driver stub and takes the host with it.
    mGLCurrent = false;
    WarnThrottled("glXMakeCurrent a echoue sur la fenetre de l'editeur");

    return false;
  }

  mGLCurrent = true;

  return true;
}

bool IGraphicsLinux::DrawableIsUsable()
{
  Display* dpy = static_cast<Display*>(mDisplay);
  if (!dpy || !mXWindow)
    return false;

  XWindowAttributes attr;
  if (!XGetWindowAttributes(dpy, static_cast<Window>(mXWindow), &attr))
    return false; // the window is gone: the error handler above already logged it

  if (attr.map_state != IsViewable || attr.width <= 0 || attr.height <= 0)
    return false;

  unsigned int glxW = 0, glxH = 0;
  glXQueryDrawable(dpy, static_cast<GLXDrawable>(mXWindow), GLX_WIDTH, &glxW);
  glXQueryDrawable(dpy, static_cast<GLXDrawable>(mXWindow), GLX_HEIGHT, &glxH);

  if (glxW == 0 || glxH == 0)
  {
    WarnThrottled("la surface GLX de l'editeur n'a plus de taille");

    return false;
  }

  return true;
}

// Milliseconds on a monotonic clock, for the throttling below.
static unsigned long long NowMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void IGraphicsLinux::WarnThrottled(const char* what)
{
  const unsigned long long now = NowMs();

  if (mLastWarnMs && now - mLastWarnMs < 2000ULL)
    return;

  mLastWarnMs = now;

  // stderr and not DBGMSG: a release build has to report this too, otherwise the window just
  // stays blank and nothing says why.
  fprintf(stderr, "IGraphicsLinux: %s (%dx%d, fenetre 0x%lx) : dessin suspendu, aucun appel OpenGL sans contexte\n", what,
          PixelWidth(), PixelHeight(), mXWindow);
}

void IGraphicsLinux::DeactivateGLContext()
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
  {
    mWayland->DeactivateGLContext();
    return;
  }
#endif

  Display* dpy = static_cast<Display*>(mDisplay);
  if (dpy && mGLXContext && mGLCurrent)
  {
    glXMakeCurrent(dpy, None, nullptr);
    mGLCurrent = false;
  }
}

// MARK: - Window

// Xlib's default error handler prints a message and calls exit(1): one mismatched request
// inside the plug-in would take the whole host down. Log it and carry on instead.
static int IgnoreXError(Display* dpy, XErrorEvent* ev)
{
  char text[128] = { 0 };
  XGetErrorText(dpy, ev->error_code, text, sizeof(text) - 1);
  // stderr and not DBGMSG: this fires on a release build too, and a plug-in that misuses X11
  // should say so instead of staying quiet.
  fprintf(stderr, "IGraphicsLinux: erreur X11 %d (%s), requete opcode %d mineure %d, ressource invalide 0x%lx\n",
          ev->error_code, text, static_cast<int>(ev->request_code), static_cast<int>(ev->minor_code),
          static_cast<unsigned long>(ev->resourceid));

  return 0;
}

bool IGraphicsLinux::WindowIsOpen()
{
#if defined IGRAPHICS_LINUX_WAYLAND
  return mXWindow != 0 || mWayland != nullptr;
#else
  return mXWindow != 0;
#endif
}

void* IGraphicsLinux::GetWindow()
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
    return mWayland->mSurface;
#endif
  return reinterpret_cast<void*>(mXWindow);
}

const char* IGraphicsLinux::GetPlatformAPIStr()
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
    return "wayland";
#endif
  return "x11";
}

void* IGraphicsLinux::OpenWindow(void* pParent)
{
#if defined IGRAPHICS_LINUX_WAYLAND
  // The dispatch rule: a parent pointer is a host container, whatever the
  // session is, and stays X11/XEmbed; a parentless editor on a Wayland session
  // - the stand-alone - goes native, and falls back to X11/XWayland if the
  // attempt fails, because no window at all is worse than a translated one.
  if (WaylandEditor::ShouldUseWayland(pParent))
  {
    mWayland = new WaylandEditor(this);
    mUIThreadRun = true;
    mUIThread = std::thread([this] {
      SetUIThreadScheduling();
      mWayland->UIRoop();
    });

    const auto readyDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);

    while (!mWayland->Ready() && !mWayland->ConnectFailed() && std::chrono::steady_clock::now() < readyDeadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));

    if (mWayland->Ready())
      return GetWindow();

    StopUIThread();
    delete mWayland;
    mWayland = nullptr;
    DBGMSG("IGraphicsLinux: the Wayland editor failed, falling back to X11/XWayland\n");
  }
#endif

  if (mXWindow)
    return GetWindow();

  if (!mDisplay)
  {
    XInitThreads();
    mDisplay = XOpenDisplay(nullptr);
    if (!mDisplay)
    {
      DBGMSG("IGraphicsLinux: XOpenDisplay failed (is DISPLAY set? Wayland hosts provide XWayland)\n");
      return nullptr;
    }

    mPrevXErrorHandler = reinterpret_cast<void*>(XSetErrorHandler(IgnoreXError));
  }

  Display* dpy = static_cast<Display*>(mDisplay);
  mScreen = DefaultScreen(dpy);
  mRootWindow = static_cast<unsigned long>(RootWindow(dpy, mScreen));

  // A fractional-scaling desktop (XWayland) does not scale what we draw, so the editor
  // has to render at the desktop's own scale, the way GDK clients do: read it once, at
  // window open, and let PixelWidth()/PixelHeight() and the mouse mapping flow from it
  // through GetPlatformWindowScale(). Applied before the window exists, so nothing tries
  // to resize anything yet; the SetScreenScale() inside the UI roop re-applies it once
  // the draw context is up.
  SetDetectedScreenScale(GetScreenScale() * DetectedScreenScale(dpy, mScreen));

  mParentWindow = pParent ? static_cast<unsigned long>(reinterpret_cast<uintptr_t>(pParent)) : mRootWindow;
  mEmbedded = (pParent != nullptr) && (mParentWindow != mRootWindow);

  if (!ChooseVisual())
    return nullptr;

  XSetWindowAttributes attrs;
  memset(&attrs, 0, sizeof(attrs));
  attrs.colormap = static_cast<Colormap>(mColormap);
  attrs.border_pixel = BlackPixel(dpy, mScreen);
  attrs.background_pixel = BlackPixel(dpy, mScreen);
  attrs.event_mask = ExposureMask | StructureNotifyMask | VisibilityChangeMask | ButtonPressMask | ButtonReleaseMask
                   | PointerMotionMask | LeaveWindowMask | KeyPressMask | KeyReleaseMask | FocusChangeMask
                   | PropertyChangeMask;

  const int w = PixelWidth();
  const int h = PixelHeight();

  XVisualInfo* vi = glXGetVisualFromFBConfig(dpy, static_cast<GLXFBConfig>(mGLXFBConfig));
  Visual* visual = vi ? static_cast<Visual*>(vi->visual) : static_cast<Visual*>(DefaultVisual(dpy, mScreen));
  const int depth = vi ? vi->depth : DefaultDepth(dpy, mScreen);
  if (vi)
    XFree(vi);

  mXWindow = static_cast<unsigned long>(
      XCreateWindow(dpy, static_cast<Window>(mParentWindow), mXOffset, mYOffset, w > 0 ? w : 1, h > 0 ? h : 1, 0, depth,
                    InputOutput, visual, CWColormap | CWBorderPixel | CWBackPixel | CWEventMask,
                    &attrs));

  if (!mXWindow)
  {
    DBGMSG("IGraphicsLinux: XCreateWindow failed\n");
    return nullptr;
  }

  mLastWidth = w;
  mLastHeight = h;

  const Atom xaXEmbedInfo = InternAtomCached(dpy, "_XEMBED_INFO");
  const Atom xaXEmbed = InternAtomCached(dpy, "_XEMBED");

  const long embedInfo[2] = { kXEmbedVersion, kXEmbedInfoSupportsXEmbed | kXEmbedInfoHandlesFocus };
  XChangeProperty(dpy, static_cast<Window>(mXWindow), xaXEmbedInfo, xaXEmbedInfo, 32, PropModeReplace,
                  reinterpret_cast<const unsigned char*>(embedInfo), 2);

  if (mEmbedded)
  {
    // The window was created as a child of the container, but XEmbed hosts wait for a
    // ReparentNotify before they acknowledge the embedding, so ask for it explicitly.
    XReparentWindow(dpy, static_cast<Window>(mXWindow), static_cast<Window>(mParentWindow), mXOffset, mYOffset);

    // Tell the container we speak XEmbed before mapping, so it can hand us focus.
    XEvent msg;
    memset(&msg, 0, sizeof(msg));
    msg.xclient.type = ClientMessage;
    msg.xclient.display = dpy;
    msg.xclient.window = static_cast<Window>(mParentWindow);
    msg.xclient.message_type = xaXEmbed;
    msg.xclient.format = 32;
    msg.xclient.data.l[0] = CurrentTime;
    msg.xclient.data.l[1] = kXEmbedEmbeddedNotify;
    msg.xclient.data.l[2] = static_cast<long>(mXWindow);   // window being embedded
    msg.xclient.data.l[3] = static_cast<long>(mParentWindow); // ... into this window
    msg.xclient.data.l[4] = kXEmbedVersion;

    XSendEvent(dpy, static_cast<Window>(mParentWindow), False, StructureNotifyMask | SubstructureNotifyMask, &msg);
  }
  else
  {
    Atom xaWmDeleteWindow = InternAtomCached(dpy, "WM_DELETE_WINDOW");  // non-const: XSetWMProtocols takes Atom*
    XSetWMProtocols(dpy, static_cast<Window>(mXWindow), &xaWmDeleteWindow, 1);

    const char* title = "iPlug2 plug-in";
    XStoreName(dpy, static_cast<Window>(mXWindow), title);
    XSetIconName(dpy, static_cast<Window>(mXWindow), title);

    XSizeHints hints;
    memset(&hints, 0, sizeof(hints));
    hints.flags = PSize | PMinSize;
    hints.min_width = hints.min_height = 1;
    XSetWMNormalHints(dpy, static_cast<Window>(mXWindow), &hints);

    // Who owns this window. The XDG desktop portal is told "put your dialog against
    // window 0x…" and answers it by looking the window up on the X server, where the
    // only two properties that connect a window to a process are these. Without
    // them a chooser opens, but on its own rather than as a child of the editor: it
    // does not raise with it, and does not go away with it.
    const Atom xaNetWmPid = InternAtomCached(dpy, "_NET_WM_PID");
    const Atom xaWmClientMachine = InternAtomCached(dpy, "WM_CLIENT_MACHINE");

    const long pid = static_cast<long>(getpid());
    XChangeProperty(dpy, static_cast<Window>(mXWindow), xaNetWmPid, XA_CARDINAL, 32, PropModeReplace, reinterpret_cast<const unsigned char*>(&pid), 1);

    char hostname[256];
    if (gethostname(hostname, sizeof(hostname)) == 0)
    {
      hostname[sizeof(hostname) - 1] = '\0';
      XChangeProperty(dpy, static_cast<Window>(mXWindow), xaWmClientMachine, XA_STRING, 8, PropModeReplace, reinterpret_cast<const unsigned char*>(hostname),
                      static_cast<int>(strlen(hostname)));
    }
  }

  // Input method, so non-ASCII typing works and the IM preedit stays out of our way.
  mInputMethod = static_cast<void*>(XOpenIM(dpy, nullptr, nullptr, nullptr));
  if (mInputMethod)
  {
    mInputContext = static_cast<void*>(
        XCreateIC(static_cast<XIM>(mInputMethod), XNInputStyle, XIMPreeditNothing | XIMStatusNothing, XNClientWindow,
                  static_cast<Window>(mXWindow), nullptr));
  }

  XMapWindow(dpy, static_cast<Window>(mXWindow));
  XFlush(dpy);

  // The UI thread takes over the GL context and initializes the view, so a single thread
  // owns both the window and the context for the whole life of the editor.
  mGLInitPending = true;
  mUIThreadRun = true;
  mUIThread = std::thread([this] {
    SetUIThreadScheduling();
    UIRoop();
  });

  return GetWindow();
}

void IGraphicsLinux::DestroyWindow()
{
  Display* dpy = static_cast<Display*>(mDisplay);

  if (dpy && mXWindow)
  {
    const Window wnd = static_cast<Window>(mXWindow);

    if (mInputContext)
    {
      XDestroyIC(static_cast<XIC>(mInputContext));
      mInputContext = nullptr;
    }

    if (mInputMethod)
    {
      XCloseIM(static_cast<XIM>(mInputMethod));
      mInputMethod = nullptr;
    }

    XUnmapWindow(dpy, wnd);
    XDestroyWindow(dpy, wnd);
    XFlush(dpy);

    if (mColormap)
    {
      XFreeColormap(dpy, static_cast<Colormap>(mColormap));
      mColormap = 0;
    }
  }

  mXWindow = 0;
}

void IGraphicsLinux::CloseWindow()
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
  {
    HideMessageBox();
    StopUIThread();
    OnViewDestroyed();
    DestroyGLContext();
    delete mWayland;
    mWayland = nullptr;
    return;
  }
#endif

  if (!mXWindow)
  {
    // Nothing left to tear down; the host's handler still comes back.
    if (mDisplay && mPrevXErrorHandler)
    {
      XSetErrorHandler(reinterpret_cast<XErrorHandler>(mPrevXErrorHandler));
      mPrevXErrorHandler = nullptr;
    }
    return;
  }

  HideMessageBox();

  StopUIThread();
  OnViewDestroyed();
  DestroyGLContext();
  DestroyWindow();

  // The handler comes back only after our last X request: a DestroyWindow on a
  // window the host already tore down would otherwise surface through the
  // host's handler, and some hosts exit() on any X error.
  if (mDisplay && mPrevXErrorHandler)
  {
    XSetErrorHandler(reinterpret_cast<XErrorHandler>(mPrevXErrorHandler));
    mPrevXErrorHandler = nullptr;
  }
}

// MARK: - Resize

void IGraphicsLinux::PlatformResize(bool parentHasResized)
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
  {
    mWayland->PlatformResize(parentHasResized);
    return;
  }
#endif

  Display* dpy = static_cast<Display*>(mDisplay);
  if (!dpy || !mXWindow)
    return;

  mLastWidth = PixelWidth();
  mLastHeight = PixelHeight();

  XResizeWindow(dpy, static_cast<Window>(mXWindow), static_cast<unsigned>(mLastWidth), static_cast<unsigned>(mLastHeight));
  XFlush(dpy);
}

void IGraphicsLinux::DrawResize()
{
  // The base class deletes NanoVG's main framebuffer and builds a new one for the new size,
  // and those are GL calls: glGenTextures(), glCheckFramebufferStatus(). A resize reaches us
  // as an X event on the window thread between two frames, where the context has been put
  // away again, and without a context the driver drops the calls and the new framebuffer comes
  // back null - the next EndFrame() would read a null pointer and the host would die.
  const bool wasCurrent = mGLCurrent; // whether the context has to be put away again at the end

  if (!TakeGLContext())
  {
    mResizePending = true; // OnDisplayTimer() runs this again once a context is available

    return;
  }

  IGRAPHICS_DRAW_CLASS::DrawResize();
  mResizePending = !MainFramebufferIsReady();

  if (!MainFramebufferIsReady())
    WarnThrottled("la surface hors ecran de l'editeur n'a pas pu etre creee");
  else
    glViewport(0, 0, static_cast<GLsizei>(PixelWidth()), static_cast<GLsizei>(PixelHeight()));

  // Put the context away only if it was this resize that took it: UIRoop() keeps it current
  // across the first layout, which loads control bitmaps into GL textures.
  if (!wasCurrent)
    DeactivateGLContext();
}

// MARK: - UI thread and event pump

void IGraphicsLinux::PostToUIThread(std::function<void()> task)
{
  if (!task || !mUIThreadRun)
    return;

  std::lock_guard<std::mutex> lock(mUITaskMutex);
  mUITasks.push_back(std::move(task));
}

void IGraphicsLinux::DrainUITasks()
{
  for (;;)
  {
    std::function<void()> task;

    {
      std::lock_guard<std::mutex> lock(mUITaskMutex);

      if (mUITasks.empty())
        return;

      task = std::move(mUITasks.front());
      mUITasks.pop_front();
    }

    task();
  }
}

void IGraphicsLinux::RegisterTimerDispatcher(bool registerDispatcher)
{
  if (mTimerDispatcherRegistered.exchange(registerDispatcher) == registerDispatcher)
    return;

  mTimerDispatcherRegistered = registerDispatcher;

  // One global slot: two plug-in windows at once would fight over it, which the other
  // platform layers avoid by delivering each tick on their own message thread.
  if (registerDispatcher)
  {
    mTimerTickHandoff = false;

    Timer_impl::SetThreadDispatcher([this](std::function<void()> task) {
      // Seeing one posted tick proves the timer thread has no tick running right now: it
      // handles one tick at a time, so everything started before this point is finished.
      mTimerTickHandoff = true;
      PostToUIThread(std::move(task));
    });
  }
  else
  {
    Timer_impl::SetThreadDispatcher(nullptr);

    std::lock_guard<std::mutex> lock(mUITaskMutex);
    mUITasks.clear();
  }
}

void IGraphicsLinux::StopUIThread()
{
  mUIThreadRun = false;

  if (mUIThread.joinable() && mUIThread.get_id() != std::this_thread::get_id())
    mUIThread.join();
  else if (mUIThread.get_id() == std::this_thread::get_id())
    mUIThread.detach();

  RegisterTimerDispatcher(false);
}

void IGraphicsLinux::SetUIThreadScheduling()
{
  // The audio path runs on the host's main thread at the ordinary scheduler
  // weight, while this thread - and any worker threads the GL stack spawns from
  // it - redraws the whole editor every frame, continuously, because the meters
  // keep it dirty. A software renderer then takes whole cores and the audio
  // blocks start missing their deadline, which is heard as pops in the sound.
  // Dropping this thread by ten nice levels keeps the scheduler feeding the
  // audio thread first whenever both want the same core. Raising the nice value
  // needs no privilege, so this never fails where it matters.
  const int rc = setpriority(PRIO_PROCESS, 0, 10);

  if (getenv("VOLUM_WL_TEST_HEARTBEAT") || getenv("VOLUM_WL_TEST_RESIZE") || getenv("VOLUM_WL_TEST_CLOSE"))
    fprintf(stderr, "[sched] thread nice %d (setpriority %s, errno %d)\n", getpriority(PRIO_PROCESS, 0),
            rc == 0 ? "ok" : "ECHEC", errno);
}

void IGraphicsLinux::UIRoop()
{
  const auto framePeriod = std::chrono::milliseconds(1000 / (mFPS > 0 ? mFPS : 60));

  Display* dpy = static_cast<Display*>(mDisplay);
  mUIThreadId = std::this_thread::get_id();

  // From here on the iPlug2 idle timer's ticks run on this thread, as they do on the
  // message thread under Windows (SetTimer posts WM_TIMER to the thread that created the
  // editor) and the main run loop under macOS. Drawing and OnIdle() must never overlap:
  // OnIdle() creates, deletes and rewrites controls, and drawing walks that same list.
  RegisterTimerDispatcher(true);

  // A tick that was already executing on the timer thread when the dispatcher was installed
  // cannot be recalled, so hold off touching the UI until a tick arrives through the queue.
  const auto handoffDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);

  while (!mTimerTickHandoff && std::chrono::steady_clock::now() < handoffDeadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));

  if (!mTimerTickHandoff)
    DBGMSG("IGraphicsLinux: no idle tick has been handed over yet, the editor may race with the timer\n");

  if (dpy)
    XLockDisplay(dpy);

  if (mGLInitPending)
  {
    CreateGLContext();

    if (mGLXContext)
    {
      OnViewInitialized(nullptr);

      // Same order as IGraphicsWin::CreateWindow(): the delegate lays the control tree out
      // here (IGEditorDelegate::LayoutUI -> mLayoutFunc), so it must happen before the first
      // draw, and SetScreenScale() is what sizes the draw context.
      SetScreenScale(GetScreenScale());
      GetDelegate()->LayoutUI(this);

      SetAllControlsDirty();
    }

    mGLInitPending = false;
    DeactivateGLContext();
  }

  // Tell the plug-in its editor is open - the call IGraphicsWin makes at the end of
  // OpenWindow, and which nothing else in iPlug2 does. It can only run here on Linux:
  // OnUIOpen pushes every parameter through OnParamChangeUI, which walks the control
  // tree, and that tree is only laid out a few lines above, on this thread. Called any
  // earlier it dereferences controls that do not exist yet - an attempt at the end of
  // OpenWindow core dumped exactly there, in NeuralAmpModeler::OnParamChangeUI.
  // Skipping it altogether is quieter but just as wrong: the plug-in's editor-open flag
  // stays false, its ProcessBlock then steps over its own meter work, and the IN and OUT
  // bars sit at zero in a window that otherwise draws, clicks and loads amps normally.
  GetDelegate()->OnUIOpen();

  if (dpy)
    XUnlockDisplay(dpy);

  while (mUIThreadRun)
  {
    PumpEvents();
    OnDisplayTimer();
    std::this_thread::sleep_for(framePeriod);
  }
}

void IGraphicsLinux::PumpEvents()
{
  DrainUITasks();

  Display* dpy = static_cast<Display*>(mDisplay);
  if (!dpy)
    return;

  XEvent ev;

  // Never block: the host drives focus and timing, so the pump only drains what is queued.
  while (mUIThreadRun && XPending(dpy) > 0)
  {
    XNextEvent(dpy, &ev);

    if (!HandleEvent(&ev))
      break;
  }
}

void IGraphicsLinux::OnDisplayTimer()
{
  Display* dpy = static_cast<Display*>(mDisplay);

  if (!dpy || !mXWindow || !mGLXContext)
    return;

  if (!DrawableIsUsable())
    return; // hidden, resized to nothing, or gone: there is no surface to draw into

  if (mResizePending)
  {
    // A resize came while no GL context could be had: try the off-screen surface again on a
    // slow clock instead of once per frame, and keep drawing off until it exists.
    const unsigned long long now = NowMs();

    if (now >= mNextResizeRetryMs)
    {
      mNextResizeRetryMs = now + 250ULL;
      DrawResize();
    }

    if (mResizePending)
      return;
  }

  IRECTList rects;
  if (!IsDirty(rects))
    return;

  if (!TakeGLContext())
    return;

  Draw(rects);
  CaptureFrameIfNeeded();
  glXSwapBuffers(dpy, static_cast<GLXDrawable>(mXWindow));

  // Same rule as the Wayland layer: the UI thread owns the context, keep it
  // current between frames - one glXMakeCurrent at the first frame, none after.
}

// Optional frame dump for the Linux test harness: VOLUM_LINUX_CAPTURE=/tmp/frame writes
// /tmp/frame.1.ppm, .2.ppm and .3.ppm. A screenshot of a GL window is black on a compositing
// server (XWayland redirects the window and never sees the DRI buffer), so the back buffer is
// read here, before the swap, instead.
void IGraphicsLinux::CaptureFrameIfNeeded()
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
  {
    mWayland->CaptureFrameIfNeeded();
    return;
  }
#endif

  static const char* prefix = getenv("VOLUM_LINUX_CAPTURE");
  static const int kFramesToGrab[3] = { 20, 60, 120 };
  static int nextGrab = 0;
  static int drawnFrames = 0;

  if (!prefix || !prefix[0] || nextGrab >= 3)
    return;

  if (++drawnFrames < kFramesToGrab[nextGrab])
    return;

  // Le dessin se fait dans la surface GLX : ce sont ses dimensions reelles qu'il faut relire,
  // pas la taille demandee de la vue.
  unsigned int glxW = 0, glxH = 0;
  glXQueryDrawable(static_cast<Display*>(mDisplay), static_cast<GLXDrawable>(mXWindow), GLX_WIDTH, &glxW);
  glXQueryDrawable(static_cast<Display*>(mDisplay), static_cast<GLXDrawable>(mXWindow), GLX_HEIGHT, &glxH);

  const int w = glxW > 0 ? glxW : PixelWidth();
  const int h = glxH > 0 ? glxH : PixelHeight();

  fprintf(stderr, "[capture] vue %d x %d, surface GLX %d x %d, buffer lu %d x %d\n", PixelWidth(), PixelHeight(), glxW,
          glxH, w, h);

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

    // OpenGL rend 4 octets par pixel, un PPM « P6 » en attend 3 : il faut retirer l'alpha,
    // sinon chaque ligne deplacee de trois octets donne une image entirement decalee.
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

IMouseInfo IGraphicsLinux::GetMouseInfo(float pixelX, float pixelY, unsigned int keyMask) const
{
  const float scale = GetTotalScale();

  IMouseInfo info;
  info.x = pixelX / scale;
  info.y = pixelY / scale;
  info.ms = IMouseMod((keyMask & Button1Mask) != 0, (keyMask & Button3Mask) != 0, (keyMask & ShiftMask) != 0,
                      (keyMask & ControlMask) != 0, (keyMask & Mod1Mask) != 0);

  return info;
}

bool IGraphicsLinux::HandleEvent(void* pEvent)
{
  XEvent& ev = *static_cast<XEvent*>(pEvent);
  Display* dpy = static_cast<Display*>(mDisplay);

  if (!dpy || !mXWindow)
    return false;

  switch (ev.type)
  {
    case Expose:
    case MapNotify:
      SetAllControlsDirty();
      break;

    case VisibilityNotify:
      if (ev.xvisibility.state != VisibilityUnobscured)
        SetAllControlsDirty();
      break;

    case ConfigureNotify:
    {
      const int w = ev.xconfigure.width;
      const int h = ev.xconfigure.height;

      if (w > 0 && h > 0 && (w != mLastWidth || h != mLastHeight))
      {
        const float oldW = static_cast<float>(mLastWidth);
        const float oldH = static_cast<float>(mLastHeight);

        mLastWidth = w;
        mLastHeight = h;

        if (oldW <= 0.f || oldH <= 0.f)
          break;

        // VoLum: the WM sized our window (maximize, tiling, a drag at the title bar). Like the corner
        // resizer in Scale mode, turn the size change into a draw scale change - the same ratio the
        // window grew by, the smaller of the two axes - so the UI follows the window instead of
        // leaving design-size content floating in the enlarged frame. GLX draws into the window
        // itself, so unlike the Wayland path (where a viewport decouples the two) the editor's size
        // has to absorb the aspect difference: the size handed to Resize() is what makes the buffer
        // come out at exactly the window's pixels, and PlatformResize()'s XResizeWindow() becomes the
        // no-op the WM already fulfilled.
        const float drawScale = GetDrawScale();
        const float newScale = drawScale * std::min(static_cast<float>(w) / oldW, static_cast<float>(h) / oldH);

        if (std::fabs(newScale - drawScale) < 0.001f)
        {
          // Aspect-only change (or the scale is clipped elsewhere): keep the draw scale and resize the
          // editor to the window without asking the platform to resize the window again (Resize()'s
          // platform step would loop). The editor size divides by the draw scale as well, so the
          // drawable PlatformResize() sizes comes out at exactly the window's pixels and its
          // XResizeWindow() is the no-op the WM already fulfilled - dividing by the screen scale alone
          // would make it ask for drawScale times the window and loop on the ConfigureNotify.
          const float editorUnitsPerPixel = GetDrawScale() * GetPlatformWindowScale();

          Resize(static_cast<int>(w / editorUnitsPerPixel + 0.5f), static_cast<int>(h / editorUnitsPerPixel + 0.5f),
                 GetDrawScale(), false);
        }
        else
        {
          const float pixelsPerEditor = newScale * GetPlatformWindowScale();

          // Coalesced to the frame tick exactly like a corner-resizer drag, so the configure stream of
          // an interactive WM resize applies one paced resize per frame.
          QueuePlatformResize(static_cast<int>(w / pixelsPerEditor + 0.5f),
                              static_cast<int>(h / pixelsPerEditor + 0.5f), newScale);
        }
      }
      break;
    }

    case FocusIn:
      if (mInputContext)
        XSetICFocus(static_cast<XIC>(mInputContext));
      SetAllControlsDirty();
      break;

    case FocusOut:
      if (mInputContext)
        XUnsetICFocus(static_cast<XIC>(mInputContext));
      break;

    case ButtonPress:
    {
      if (ev.xbutton.button >= Button4) // wheel: 4/5 vertical, 6/7 horizontal
      {
#ifdef Button6
        const bool reverse = ev.xbutton.button == Button5 || ev.xbutton.button == Button7;
#else
        const bool reverse = ev.xbutton.button == Button5;
#endif
        const float delta = reverse ? -1.f : 1.f;

        const IMouseInfo info = GetMouseInfo(static_cast<float>(ev.xbutton.x), static_cast<float>(ev.xbutton.y), ev.xbutton.state);
        OnMouseWheel(info.x, info.y, info.ms, delta);
        break;
      }

      const bool doubleClick = ev.xbutton.button == mLastClickButton && (ev.xbutton.time - mLastClickTime) <= kDoubleClickIntervalMS
                            && abs(ev.xbutton.x - mLastClickX) <= kDoubleClickDistancePx
                            && abs(ev.xbutton.y - mLastClickY) <= kDoubleClickDistancePx;

      mLastClickTime = ev.xbutton.time;
      mLastClickButton = ev.xbutton.button;
      mLastClickX = ev.xbutton.x;
      mLastClickY = ev.xbutton.y;

      IMouseInfo info = GetMouseInfo(static_cast<float>(ev.xbutton.x), static_cast<float>(ev.xbutton.y), ev.xbutton.state);
      mMouseX = info.x;
      mMouseY = info.y;

      if (doubleClick)
      {
        OnMouseDblClick(info.x, info.y, info.ms);
      }
      else
      {
        std::vector<IMouseInfo> list{ info };
        OnMouseDown(list);
      }
      break;
    }

    case ButtonRelease:
    {
      if (ev.xbutton.button >= Button4)
        break;

      IMouseInfo info = GetMouseInfo(static_cast<float>(ev.xbutton.x), static_cast<float>(ev.xbutton.y), ev.xbutton.state);
      mMouseX = info.x;
      mMouseY = info.y;

      std::vector<IMouseInfo> list{ info };
      OnMouseUp(list);
      break;
    }

    case MotionNotify:
    {
      IMouseInfo info = GetMouseInfo(static_cast<float>(ev.xmotion.x), static_cast<float>(ev.xmotion.y), ev.xmotion.state);
      info.dX = info.x - mMouseX;
      info.dY = info.y - mMouseY;
      mMouseX = info.x;
      mMouseY = info.y;

      std::vector<IMouseInfo> list{ info };
      OnMouseDrag(list);
      break;
    }

    case LeaveNotify:
      if (ev.xcrossing.mode != NotifyGrab && ev.xcrossing.mode != NotifyUngrab)
        OnMouseOut();
      break;

    case KeyPress:
    case KeyRelease:
    {
      char utf8[8] = { 0 };
      KeySym keysym = NoSymbol;
      int len = 0;

      if (mInputContext)
        len = Xutf8LookupString(static_cast<XIC>(mInputContext), &ev.xkey, utf8, sizeof(utf8) - 1, &keysym, nullptr);
      else
        len = XLookupString(&ev.xkey, utf8, sizeof(utf8) - 1, &keysym, nullptr);

      if (keysym == NoSymbol)
        keysym = XLookupKeysym(&ev.xkey, (ev.xkey.state & ShiftMask) ? 1 : 0);

      if (!len && !keysym)
        break;

      utf8[sizeof(utf8) - 1] = '\0';

      IKeyPress key(utf8, KeysymToVK(keysym), (ev.xkey.state & ShiftMask) != 0, (ev.xkey.state & ControlMask) != 0,
                    (ev.xkey.state & Mod1Mask) != 0);

      if (ev.type == KeyPress)
        OnKeyDown(mMouseX, mMouseY, key);
      else
        OnKeyUp(mMouseX, mMouseY, key);
      break;
    }

    case ClientMessage:
    {
      const Atom xaXEmbed = InternAtomCached(dpy, "_XEMBED");

      if (ev.xclient.message_type == xaXEmbed)
      {
        switch (ev.xclient.data.l[0])
        {
          case kXEmbedRequestFocus:
            XSetInputFocus(dpy, static_cast<Window>(mXWindow), RevertToParent, CurrentTime);
            break;
          case kXEmbedFocusIn:
            if (mInputContext)
              XSetICFocus(static_cast<XIC>(mInputContext));
            SetAllControlsDirty();
            break;
          case kXEmbedFocusOut:
            if (mInputContext)
              XUnsetICFocus(static_cast<XIC>(mInputContext));
            break;
          case kXEmbedWindowActivate:
            SetAllControlsDirty();
            break;
          default:
            break;
        }
        return true;
      }
      break;
    }

    case SelectionRequest:
      ServeClipboardRequest(&ev.xselectionrequest);
      break;

    case SelectionNotify:
      if (mClipWindow && ev.xselection.requestor == static_cast<Window>(mClipWindow))
        ReadClipboardReply(&ev);
      break;

    case DestroyNotify:
      if (ev.xdestroywindow.window == static_cast<Window>(mXWindow))
      {
        // The host tore the editor down under us: drop the handle, free the GL
        // context (X window destruction does not destroy GLX contexts), and stop
        // pumping. We are on the UI thread, so glX calls are safe here.
        mXWindow = 0;
        if (mGLXContext)
        {
          glXMakeCurrent(dpy, None, nullptr);
          glXDestroyContext(dpy, static_cast<GLXContext>(mGLXContext));
          mGLXContext = nullptr;
        }
        mGLCurrent = false;
        mUIThreadRun = false;
        return false;
      }
      break;

    default:
      break;
  }

  return true;
}

// MARK: - Mouse cursor

void IGraphicsLinux::GetMouseLocation(float& x, float& y) const
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
  {
    mWayland->GetMouseLocation(x, y);
    return;
  }
#endif

  Display* dpy = static_cast<Display*>(mDisplay);

  if (dpy && mXWindow)
  {
    Window rootReturn = 0, childReturn = 0;
    int rootX = 0, rootY = 0, winX = 0, winY = 0;
    unsigned int mask = 0;

    if (XQueryPointer(dpy, static_cast<Window>(mXWindow), &rootReturn, &childReturn, &rootX, &rootY, &winX, &winY, &mask))
    {
      mMouseX = static_cast<float>(winX) / GetTotalScale();
      mMouseY = static_cast<float>(winY) / GetTotalScale();
    }
  }

  x = mMouseX;
  y = mMouseY;
}

unsigned long IGraphicsLinux::CursorFor(ECursor cursorType)
{
  Display* dpy = static_cast<Display*>(mDisplay);
  if (!dpy)
    return 0;

  const int key = static_cast<int>(cursorType);
  auto it = mCursors.find(key);
  if (it != mCursors.end())
    return it->second;

  unsigned int shape = XC_left_ptr;

  switch (cursorType)
  {
    case ECursor::ARROW: shape = XC_left_ptr; break;
    case ECursor::IBEAM: shape = XC_xterm; break;
    case ECursor::WAIT: case ECursor::APPSTARTING: shape = XC_watch; break;
    case ECursor::UPARROW: shape = XC_center_ptr; break;
    case ECursor::HELP: shape = XC_question_arrow; break;
    case ECursor::CROSS: shape = XC_crosshair; break;
    case ECursor::SIZENS: shape = XC_sb_v_double_arrow; break;
    case ECursor::SIZEWE: shape = XC_sb_h_double_arrow; break;
    case ECursor::SIZENWSE: shape = XC_top_left_corner; break;
    case ECursor::SIZENESW: shape = XC_top_right_corner; break;
    case ECursor::SIZEALL: shape = XC_fleur; break;
    case ECursor::INO: shape = XC_cross; break;
    case ECursor::HAND: shape = XC_hand2; break;
    default: shape = XC_left_ptr; break;
  }

  const unsigned long cursor = static_cast<unsigned long>(XCreateFontCursor(dpy, shape));
  mCursors[key] = cursor;

  return cursor;
}

ECursor IGraphicsLinux::SetMouseCursor(ECursor cursorType)
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
    return mWayland->SetMouseCursor(cursorType);
#endif

  Display* dpy = static_cast<Display*>(mDisplay);
  const ECursor previous = mCursorType;
  mCursorType = cursorType;

  if (dpy && mXWindow && !mCursorHidden)
  {
    XDefineCursor(dpy, static_cast<Window>(mXWindow), static_cast<Cursor>(CursorFor(cursorType)));
    XFlush(dpy);
  }

  return previous;
}

void IGraphicsLinux::HideMouseCursor(bool hide, bool lock)
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
  {
    mWayland->HideMouseCursor(hide, lock);
    return;
  }
#endif

  Display* dpy = static_cast<Display*>(mDisplay);
  if (!dpy || !mXWindow || mCursorHidden == hide)
    return;

  const Window wnd = static_cast<Window>(mXWindow);

  if (hide)
  {
    if (!mBlankCursor)
    {
      static char blankBits[1] = { 0 };
      XColor blank{ 0, 0, 0, 0, 0, 0 };
      const Pixmap pixmap = XCreateBitmapFromData(dpy, wnd, blankBits, 1, 1);
      mBlankCursor = static_cast<unsigned long>(XCreatePixmapCursor(dpy, pixmap, pixmap, &blank, &blank, 0, 0));
      XFreePixmap(dpy, pixmap);
    }

    XDefineCursor(dpy, wnd, static_cast<Cursor>(mBlankCursor));
    if (lock)
      XGrabPointer(dpy, wnd, True, 0, GrabModeAsync, GrabModeAsync, wnd, None, CurrentTime);
  }
  else
  {
    XDefineCursor(dpy, wnd, static_cast<Cursor>(CursorFor(mCursorType)));
    if (lock)
      XUngrabPointer(dpy, CurrentTime);
  }

  mCursorHidden = hide;
  XFlush(dpy);
}

void IGraphicsLinux::MoveMouseCursor(float x, float y)
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
  {
    mWayland->MoveMouseCursor(x, y);
    return;
  }
#endif

  Display* dpy = static_cast<Display*>(mDisplay);
  if (!dpy || !mXWindow)
    return;

  XWarpPointer(dpy, None, static_cast<Window>(mXWindow), 0, 0, 0, 0, static_cast<int>(x * GetTotalScale()),
               static_cast<int>(y * GetTotalScale()));
  XFlush(dpy);
}

// MARK: - Editing

void IGraphicsLinux::ForceEndUserEdit()
{
  ReleaseMouseCapture();
}

// MARK: - Dialogs and URL launching

/** The message box ShowMessageBox draws when there is no native one to ask for: a dimmed
 * canvas, a panel with the caption, the message wrapped to the panel and the buttons the
 * type asks for. Attached last to the control stack, so it draws on top and takes every
 * click while it is up - the same in-app route the pop-up menu and the text entry take. */
class LinuxMessageBoxControl final : public IControl
{
public:
  LinuxMessageBoxControl() : IControl(IRECT()) { Hide(true); }

  bool IsShown() const { return !IsHidden(); }

  void Show(const char* caption, const char* message, EMsgBoxType type,
            IMsgBoxCompletionHandlerFunc handler, const IRECT& canvas)
  {
    mCaption = caption ? caption : "";
    mMessage = message ? message : "";
    mType = type;
    mHandler = std::move(handler);
    mLines.clear();
    mLineRects.clear();
    mButtons.clear();
    mRECT = canvas;
    mTargetRECT = canvas;
    Hide(false);
  }

  void Dismiss(EMsgBoxResult result)
  {
    const auto handler = std::move(mHandler);
    mHandler = nullptr;
    Hide(true); // marks the area dirty, so the frame after this one repaints without the box
    mButtons.clear(); // the rects die with the box: a reader must not see the previous answer's buttons

    if (handler)
      handler(result);
  }

  void Draw(IGraphics& g) override
  {
    if (IsHidden())
      return; // a dismissed box must not re-layout itself: iPlug 2 still draws control 0 while hidden

    const IRECT canvas = g.GetBounds();

    if (canvas != mRECT) // the window was resized while the box was up
    {
      mRECT = canvas;
      mTargetRECT = canvas;
      mLines.clear();
      mLineRects.clear();
      mButtons.clear();
    }

    if (mButtons.empty())
      Layout(g);

    g.FillRect(kOverlayColor, mRECT);

    g.FillRoundRect(kPanelColor, mPanel, kPanelRadius);
    g.DrawRoundRect(kBorderColor, mPanel, kPanelRadius);

    if (!mCaption.empty())
      g.DrawText(kTitleText, mCaption.c_str(), mTitleRect);

    for (size_t i = 0; i < mLines.size() && i < mLineRects.size(); ++i)
      g.DrawText(kBodyText, mLines[i].c_str(), mLineRects[i]);

    for (const auto& b : mButtons)
    {
      g.FillRoundRect(b.rect.Contains(mMouseX, mMouseY) ? kButtonHoverColor : kButtonColor,
                      b.rect, kButtonRadius);
      g.DrawRoundRect(kBorderColor, b.rect, kButtonRadius);
      g.DrawText(kButtonText, b.label, b.rect);
    }
  }

  void OnMouseDown(float x, float y, const IMouseMod& mod) override
  {
    for (const auto& b : mButtons)
    {
      if (b.rect.Contains(x, y))
      {
        Dismiss(b.result);
        return;
      }
    }
  }

  void OnMouseOver(float x, float y, const IMouseMod& mod) override
  {
    mMouseX = x;
    mMouseY = y;
    SetDirty(false);
  }

  void OnMouseOut() override { SetDirty(false); }

  IRECT ButtonRect(int index) const
  {
    return (index >= 0 && index < static_cast<int>(mButtons.size())) ? mButtons[index].rect : IRECT();
  }

private:
  struct MessageBoxButton
  {
    IRECT rect;
    const char* label;
    EMsgBoxResult result;
  };

  struct ButtonSpec
  {
    const char* label;
    EMsgBoxResult result;
  };

  static std::vector<ButtonSpec> ButtonsFor(EMsgBoxType type)
  {
    switch (type)
    {
      case kMB_OKCANCEL: return { { "OK", kOK }, { "Cancel", kCANCEL } };
      case kMB_YESNO: return { { "Yes", kYES }, { "No", kNO } };
      case kMB_YESNOCANCEL: return { { "Yes", kYES }, { "No", kNO }, { "Cancel", kCANCEL } };
      case kMB_RETRYCANCEL: return { { "Retry", kRETRY }, { "Cancel", kCANCEL } };
      case kMB_OK: default: return { { "OK", kOK } };
    }
  }

  void Layout(IGraphics& g)
  {
    mLines.clear();
    mLineRects.clear();
    mButtons.clear();

    const float panelMaxW = std::min(mRECT.W() - 2 * kMargin, kPanelMaxWidth);
    const float textMaxW = panelMaxW - 2 * kPadding;

    WrapMessage(g, textMaxW);

    float bodyMaxW = 0.f;

    for (const auto& line : mLines)
      bodyMaxW = std::max(bodyMaxW, TextWidth(g, kBodyText, line.c_str()));

    const float titleW = TextWidth(g, kTitleText, mCaption.c_str());

    const auto buttons = ButtonsFor(mType);
    float buttonsW = -kButtonGap;

    for (const auto& b : buttons)
      buttonsW += std::max(TextWidth(g, kButtonText, b.label) + 2 * kButtonPadX, kButtonMinWidth) + kButtonGap;

    const float contentW = std::max(std::max(titleW, bodyMaxW), buttonsW);
    const float panelW = std::min(panelMaxW, std::max(contentW + 2 * kPadding, kPanelMinWidth));
    const float panelH = kPadding + kTitleHeight + kTitleGap
                       + static_cast<float>(mLines.size()) * kLineHeight + kBodyGap
                       + kButtonHeight + kPadding;

    mPanel = IRECT(mRECT.MW() - panelW / 2.f, mRECT.MH() - panelH / 2.f,
                   mRECT.MW() + panelW / 2.f, mRECT.MH() + panelH / 2.f);

    mTitleRect = IRECT(mPanel.L + kPadding, mPanel.T + kPadding,
                       mPanel.R - kPadding, mPanel.T + kPadding + kTitleHeight);

    float y = mTitleRect.B + kTitleGap;

    for (const auto& line : mLines)
    {
      mLineRects.push_back(IRECT(mPanel.L + kPadding, y, mPanel.R - kPadding, y + kLineHeight));
      y += kLineHeight;
    }

    // The row is centered in the panel, the way the macOS alert lays its buttons out: a
    // single OK sits on the panel's vertical center line, which is also what makes the
    // box clickable from a script without measuring the fonts twice. The floor keeps the
    // buttons clickable even when no font is loaded and every measure comes back zero.
    std::vector<float> widths;

    for (const auto& b : buttons)
      widths.push_back(std::max(TextWidth(g, kButtonText, b.label) + 2 * kButtonPadX, kButtonMinWidth));

    float rowW = -kButtonGap;

    for (float w : widths)
      rowW += w + kButtonGap;

    float x = mPanel.MW() - rowW / 2.f;

    for (size_t i = 0; i < buttons.size(); ++i)
    {
      mButtons.push_back({ IRECT(x, mPanel.B - kPadding - kButtonHeight, x + widths[i], mPanel.B - kPadding),
                           buttons[i].label, buttons[i].result });
      x += widths[i] + kButtonGap;
    }
  }

  /** With no font loaded, NanoVG measures out of an uninitialized bounds rect: NaN would
   * poison every wrap comparison and the buttons end up nowhere. A measure that is not a
   * number counts as zero, and the floors in Layout keep the box usable. */
  float TextWidth(IGraphics& g, const IText& text, const char* str) const
  {
    IRECT measure;
    const float w = g.MeasureText(text, str, measure);
    return std::isfinite(w) ? w : 0.f;
  }

  void WrapMessage(IGraphics& g, float maxWidth)
  {
    std::size_t start = 0;

    while (start <= mMessage.size())
    {
      const std::size_t nl = mMessage.find('\n', start);
      const std::string paragraph = mMessage.substr(start, nl == std::string::npos ? std::string::npos : nl - start);

      WrapParagraph(g, paragraph, maxWidth);

      if (nl == std::string::npos)
        break;

      start = nl + 1;
    }
  }

  void WrapParagraph(IGraphics& g, const std::string& paragraph, float maxWidth)
  {
    if (paragraph.empty())
    {
      mLines.push_back({});
      return;
    }

    std::string line;
    std::size_t start = 0;

    while (start < paragraph.size())
    {
      const std::size_t end = paragraph.find(' ', start);
      std::string word = paragraph.substr(start, end == std::string::npos ? std::string::npos : end - start);

      if (!word.empty())
      {
        if (TextWidth(g, kBodyText, word.c_str()) > maxWidth)
          word = BreakWord(g, word, maxWidth);

        const std::string candidate = line.empty() ? word : line + " " + word;

        if (TextWidth(g, kBodyText, candidate.c_str()) <= maxWidth || line.empty())
          line = candidate;
        else
        {
          mLines.push_back(line);
          line = word;
        }
      }

      start = (end == std::string::npos) ? paragraph.size() : end + 1;
    }

    if (!line.empty())
      mLines.push_back(line);
  }

  std::string BreakWord(IGraphics& g, const std::string& word, float maxWidth)
  {
    std::string piece;

    for (char c : word)
    {
      const std::string candidate = piece + c;

      if (!piece.empty() && TextWidth(g, kBodyText, candidate.c_str()) > maxWidth)
      {
        mLines.push_back(piece);
        piece = c;
      }
      else
        piece = candidate;
    }

    return piece;
  }

  static constexpr float kMargin = 24.f;
  static constexpr float kPadding = 20.f;
  static constexpr float kPanelMaxWidth = 460.f;
  static constexpr float kPanelMinWidth = 260.f;
  static constexpr float kPanelRadius = 6.f;
  static constexpr float kTitleHeight = 24.f;
  static constexpr float kTitleGap = 12.f;
  static constexpr float kLineHeight = 22.f;
  static constexpr float kBodyGap = 16.f;
  static constexpr float kButtonHeight = 30.f;
  static constexpr float kButtonPadX = 14.f;
  static constexpr float kButtonMinWidth = 64.f;
  static constexpr float kButtonGap = 10.f;
  static constexpr float kButtonRadius = 4.f;

  const IColor kOverlayColor = IColor(110, 0, 0, 0);
  const IColor kPanelColor = IColor(242, 250, 250, 250);
  const IColor kBorderColor = IColor(255, 90, 90, 90);
  const IColor kButtonColor = IColor(255, 228, 228, 228);
  const IColor kButtonHoverColor = IColor(255, 205, 205, 205);

  IText kTitleText = IText(17.f, COLOR_BLACK, nullptr, EAlign::Center, EVAlign::Middle);
  IText kBodyText = IText(15.f, COLOR_BLACK, nullptr, EAlign::Center, EVAlign::Middle);
  IText kButtonText = IText(14.f, COLOR_BLACK, nullptr, EAlign::Center, EVAlign::Middle);

  std::string mCaption;
  std::string mMessage;
  EMsgBoxType mType = kMB_OK;
  IMsgBoxCompletionHandlerFunc mHandler;
  IRECT mPanel;
  IRECT mTitleRect;
  std::vector<std::string> mLines;
  std::vector<IRECT> mLineRects;
  std::vector<MessageBoxButton> mButtons;
  float mMouseX = -1.f;
  float mMouseY = -1.f;
};

EMsgBoxResult IGraphicsLinux::ShowMessageBox(const char* str, const char* caption, EMsgBoxType type,
                                             IMsgBoxCompletionHandlerFunc completionHandler)
{
  // The desktop's own message box does not exist: no portal offers one, and a Qt dialog
  // is not worth a toolkit dependency inside a plug-in. What shows instead is the in-app
  // box above, on the same thread as every other control (the window thread; a request
  // from another thread is handed over through the queue the event pump drains).
  if (WindowIsOpen())
  {
    auto show = [this, message = str ? std::string(str) : std::string(),
                 title = caption ? std::string(caption) : std::string(), type, completionHandler]()
    {
      if (!mMessageBoxControl)
      {
        mMessageBoxControl = new LinuxMessageBoxControl();
        AttachControl(mMessageBoxControl);
      }

      mMessageBoxControl->Show(title.c_str(), message.c_str(), type, completionHandler, GetBounds());
    };

    if (mUIThreadId == std::this_thread::get_id())
      show();
    else
      PostToUIThread(std::move(show));

    // The user's answer arrives through the completion handler, so there is no result to
    // return yet - the value iPlug 2 documents for a box that cannot answer inline.
    return kNoResult;
  }

  // No window to draw the box into (headless runner, build container): report and move on,
  // which is what the probe documents in CI.
  DBGMSG("IGraphicsLinux::ShowMessageBox [%s] %s\n", caption ? caption : "", str ? str : "");

  const EMsgBoxResult result = (kMB_YESNO == type || kMB_YESNOCANCEL == type) ? kYES : kOK;

  if (completionHandler)
    completionHandler(result);

  return result;
}

void IGraphicsLinux::HideMessageBox()
{
  if (mMessageBoxControl && mMessageBoxControl->IsShown())
    mMessageBoxControl->Dismiss(kCANCEL);
}

IRECT IGraphicsLinux::GetMessageBoxButtonRect(int index) const
{
  return mMessageBoxControl ? mMessageBoxControl->ButtonRect(index) : IRECT();
}

#ifdef VOLUM_HAVE_PORTAL

namespace
{

/** iPlug's extension list to the portal's type menu lives with the portal client,
 *  so the translation is the one the scripted test drives (see test/portal-test.bash).
 */

/** Everything up to and including the last slash, or "" when there is none. */
std::string folderOf(const std::string& path)
{
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}

/** The last component of a path. */
std::string nameOf(const std::string& path)
{
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

/** Whether this window says it belongs to this process. _NET_WM_PID is the only
 *  property on an X11 window that says so, and a window that does not carry it says
 *  nothing either way, which is why the climb below stops at the first that does. */
bool windowIsOurs(Display* dpy, ::Window window, Atom property, unsigned long ourPid)
{
  Atom type = None;
  int format = 0;
  unsigned long items = 0, bytesLeft = 0;
  unsigned char* data = nullptr;

  if (XGetWindowProperty(dpy, window, property, 0, 1, False, XA_CARDINAL, &type, &format, &items, &bytesLeft, &data) != Success || !data)
    return false;

  const bool ours = format == 32 && items >= 1 && *reinterpret_cast<unsigned long*>(data) == ourPid;
  XFree(data);

  return ours;
}

/** "x11:0x…" for the desktop to place its dialog against. Our own window is seldom
 *  the one the desktop knows: an editor embedded in a host is a child of the host's
 *  window, and the standalone's editor is a child of the window the host made for
 *  it. So climb the tree until an ancestor claims this process as its own and hand
 *  that window over - it is our process either way, a plug-in runs inside its host,
 *  and that is exactly why the dialog lands in front of the window the user is
 *  looking at and goes away with it. */
std::string portalParentWindow(Display* dpy, unsigned long window)
{
  if (!dpy || !window)
    return std::string();

  const unsigned long ourPid = static_cast<unsigned long>(getpid());
  const Atom xaNetWmPid = XInternAtom(dpy, "_NET_WM_PID", False);
  ::Window current = static_cast<::Window>(window);

  for (int depth = 0; depth < 8 && current; ++depth)
  {
    if (windowIsOurs(dpy, current, xaNetWmPid, ourPid))
    {
      char id[32];
      std::snprintf(id, sizeof(id), "x11:0x%lx", static_cast<unsigned long>(current));
      return std::string(id);
    }

    ::Window root = 0, parent = 0;
    ::Window* children = nullptr;
    unsigned int nChildren = 0;

    if (XQueryTree(dpy, current, &root, &parent, &children, &nChildren) == 0)
      break;

    if (children)
      XFree(children);

    if (!parent || parent == root || parent == current)
      break; // nothing of ours above the root, and a window cannot be its own parent

    current = parent;
  }

  return std::string();
}

/** The request, then the desktop's answer - with one retry. Some portals refuse a
 *  whole request over a parent window they cannot make sense of, and losing the
 *  dialog altogether is worse than losing the link between the two windows. */
EPortalResult askDesktop(PortalFileRequest& request, std::vector<std::string>& pathsOut, std::string& errorOut, const char* who)
{
  EPortalResult result = PortalChooseFiles(request, pathsOut, errorOut);

  if (result == EPortalResult::Failed && !request.mParentWindow.empty())
  {
    DBGMSG("IGraphicsLinux::%s: the desktop refused the dialog (%s); asking again without a parent window\n", who, errorOut.c_str());
    request.mParentWindow.clear();
    result = PortalChooseFiles(request, pathsOut, errorOut);
  }

  return result;
}

} // namespace

#endif

void IGraphicsLinux::PromptForFile(WDL_String& fileName, WDL_String& path, EFileAction action, const char* ext,
                                   IFileDialogCompletionHandlerFunc completionHandler)
{
  // Both branches name the action the same way: the no-portal branch logs it too.
  const bool save = action == EFileAction::Save;

#ifdef VOLUM_HAVE_PORTAL

  PortalFileRequest request;
  request.mMethod = save ? "SaveFile" : "OpenFile";
  request.mTitle = save ? "Save" : "Open";
  request.mParentWindow = portalParentWindow(static_cast<Display*>(mDisplay), mXWindow);
  request.mFilters = PortalFiltersFromExtensions(ext);

  // iPlug spells the same thing two ways: the Windows back end is handed a whole
  // path in fileName and a folder in path, the Cocoa one a bare name and a folder.
  // Take whichever of the two carries a folder, and keep the name whole.
  std::string givenPath(path.Get() ? path.Get() : "");
  std::string givenName(fileName.GetLength() ? fileName.Get() : "");

  if (!givenName.empty() && givenName.find('/') != std::string::npos)
  {
    if (givenPath.empty())
      givenPath = folderOf(givenName);
    givenName = nameOf(givenName);
  }

  while (!givenPath.empty() && givenPath.back() == '/')
    givenPath.pop_back(); // the portal wants a folder, not a folder with a slash

  request.mInitialPath = givenPath;
  request.mInitialName = save ? givenName : std::string();

  std::vector<std::string> picked;
  std::string error;
  const EPortalResult result = askDesktop(request, picked, error, "PromptForFile");

  if (result != EPortalResult::Chosen || picked.empty())
  {
    if (result == EPortalResult::Failed)
      DBGMSG("IGraphicsLinux::PromptForFile: %s\n", error.c_str());

    fileName.Set("");
    path.Set("");

    if (completionHandler)
      completionHandler(fileName, path);
    return;
  }

  // Both come back the way Windows reports them - the whole path in fileName, its
  // folder with a trailing separator in path - because the plug-in code that reads
  // them is the Windows code, and it opens the path it is given.
  fileName.Set(picked.front().c_str());
  path.Set(folderOf(picked.front()).c_str());

  if (completionHandler)
    completionHandler(fileName, path);
#else
  DBGMSG("IGraphicsLinux::PromptForFile: no portal in this build, so no dialog (%s, ext '%s')\n", save ? "save" : "open", ext ? ext : "");

  fileName.Set("");
  path.Set("");

  if (completionHandler)
    completionHandler(fileName, path);
#endif
}

void IGraphicsLinux::PromptForFiles(WDL_String& path, std::vector<WDL_String>& fileNames, const char* ext)
{
#ifdef VOLUM_HAVE_PORTAL
  PortalFileRequest request;
  request.mTitle = "Open";
  request.mParentWindow = portalParentWindow(static_cast<Display*>(mDisplay), mXWindow);
  request.mFilters = PortalFiltersFromExtensions(ext);
  request.mMultiple = true;

  std::string folder(path.Get() ? path.Get() : "");
  while (!folder.empty() && folder.back() == '/')
    folder.pop_back();
  request.mInitialPath = folder;

  std::vector<std::string> picked;
  std::string error;
  const EPortalResult result = askDesktop(request, picked, error, "PromptForFiles");

  fileNames.clear();

  if (result != EPortalResult::Chosen || picked.empty())
  {
    if (result == EPortalResult::Failed)
      DBGMSG("IGraphicsLinux::PromptForFiles: %s\n", error.c_str());

    path.Set("");
    return;
  }

  // As IGraphics.h documents it: every entry a full path. The folder is reported
  // from the first of them, which is what the caller uses as its "last place we
  // were" hint for the next time.
  for (const std::string& file : picked)
    fileNames.emplace_back(file.c_str());

  path.Set(folderOf(picked.front()).c_str());
#else
  DBGMSG("IGraphicsLinux::PromptForFiles: no portal in this build, so no dialog (ext '%s')\n", ext ? ext : "");

  path.Set("");
  fileNames.clear();
#endif
}

void IGraphicsLinux::PromptForDirectory(WDL_String& dir, IFileDialogCompletionHandlerFunc completionHandler)
{
#ifdef VOLUM_HAVE_PORTAL
  PortalFileRequest request;
  request.mTitle = "Choose a folder";
  request.mParentWindow = portalParentWindow(static_cast<Display*>(mDisplay), mXWindow);
  request.mDirectory = true; // the option arrived in portal version 3; older desktops ignore it and offer files

  std::string folder(dir.Get() ? dir.Get() : "");
  while (!folder.empty() && folder.back() == '/')
    folder.pop_back();
  request.mInitialPath = folder;

  std::vector<std::string> picked;
  std::string error;
  const EPortalResult result = askDesktop(request, picked, error, "PromptForDirectory");

  if (result != EPortalResult::Chosen || picked.empty())
  {
    if (result == EPortalResult::Failed)
      DBGMSG("IGraphicsLinux::PromptForDirectory: %s\n", error.c_str());

    dir.Set("");

    if (completionHandler)
      completionHandler(dir, dir);
    return;
  }

  dir.Set(picked.front().c_str());

  if (completionHandler)
    completionHandler(dir, dir);
#else
  DBGMSG("IGraphicsLinux::PromptForDirectory: no portal in this build, so no dialog\n");

  dir.Set("");

  if (completionHandler)
    completionHandler(dir, dir);
#endif
}

bool IGraphicsLinux::PromptForColor(IColor& color, const char* str, IColorPickerHandlerFunc func)
{
#ifdef VOLUM_HAVE_PORTAL
  double rgb[3] = {0.0, 0.0, 0.0};
  std::string error;
  std::string parent = portalParentWindow(static_cast<Display*>(mDisplay), mXWindow);
  const char* title = str && *str ? str : "Choose a color";

  EPortalResult result = PortalPickColor(rgb, parent.c_str(), title, error);
  if (result == EPortalResult::Failed && !parent.empty())
  {
    DBGMSG("IGraphicsLinux::PromptForColor: the desktop refused the dialog (%s); asking again without a parent window\n", error.c_str());
    parent.clear();
    result = PortalPickColor(rgb, parent.c_str(), title, error);
  }

  if (result != EPortalResult::Chosen)
  {
    DBGMSG("IGraphicsLinux::PromptForColor: %s\n", error.empty() ? "the colour prompt was cancelled" : error.c_str());
    return false;
  }

  // The portal has no alpha, so the colour keeps the one the control had.
  color.Set(color.A, static_cast<int>(rgb[0] * 255.0 + 0.5), static_cast<int>(rgb[1] * 255.0 + 0.5), static_cast<int>(rgb[2] * 255.0 + 0.5));
  color.Clamp();

  if (func)
    func(color);

  return true;
#else
  DBGMSG("IGraphicsLinux::PromptForColor: no portal in this build, so no dialog (%s)\n", str ? str : "");
  return false;
#endif
}

bool IGraphicsLinux::OpenURL(const char* url, const char* msgWindowTitle, const char* confirmMsg, const char* errMsgOnFailure)
{
  if (!url || !*url)
    return false;

  if (SpawnProcess("xdg-open", url))
    return true;

  DBGMSG("IGraphicsLinux::OpenURL failed for '%s'\n", url);
  return false;
}

bool IGraphicsLinux::RevealPathInExplorerOrFinder(WDL_String& path, bool select)
{
  WDL_String folder(path);
  const char* filePart = folder.get_filepart();

  if (filePart && *filePart)
    folder.SetLen(static_cast<int>(filePart - folder.Get()));

  return SpawnProcess("xdg-open", folder.Get());
}

// MARK: - Clipboard

void IGraphicsLinux::ServeClipboardRequest(void* pRequestEvent)
{
  Display* dpy = static_cast<Display*>(mDisplay);
  if (!dpy)
    return;

  XSelectionRequestEvent& req = *static_cast<XSelectionRequestEvent*>(pRequestEvent);

  XEvent reply;
  memset(&reply, 0, sizeof(reply));
  reply.xselection.type = SelectionNotify;
  reply.xselection.display = dpy;
  reply.xselection.requestor = req.requestor;
  reply.xselection.selection = req.selection;
  reply.xselection.target = req.target;
  reply.xselection.property = None;
  reply.xselection.time = req.time;

  const Atom xaTargets = InternAtomCached(dpy, "TARGETS");
  const Atom xaUtf8String = InternAtomCached(dpy, "UTF8_STRING");
  const Atom xaString = XA_STRING;

  // Copy the text out under the mutex so a concurrent paste cannot reassign it
  // mid-XChangeProperty.
  std::string clip;
  {
    std::lock_guard<std::mutex> lock(mClipMutex);
    clip = mClipText;
  }

  if (req.property != None && !clip.empty())
  {
    if (req.target == xaTargets)
    {
      const Atom targets[3] = { xaTargets, xaUtf8String, xaString };
      XChangeProperty(dpy, req.requestor, req.property, XA_ATOM, 32, PropModeReplace,
                      reinterpret_cast<const unsigned char*>(targets), 3);
    }
    else if (req.target == xaUtf8String || req.target == xaString || req.target == AnyPropertyType)
    {
      const Atom type = req.target == AnyPropertyType ? xaString : req.target;
      XChangeProperty(dpy, req.requestor, req.property, type, 8, PropModeReplace,
                      reinterpret_cast<const unsigned char*>(clip.data()), static_cast<int>(clip.size()));
    }
    else
    {
      XSendEvent(dpy, req.requestor, False, 0, &reply); // property None = refused
      XFlush(dpy);
      return;
    }

    reply.xselection.property = req.property;
  }

  XSendEvent(dpy, req.requestor, False, 0, &reply);
  XFlush(dpy);
}

bool IGraphicsLinux::SetTextInClipboard(const char* str)
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
    return mWayland->SetTextInClipboard(str);
#endif

  Display* dpy = static_cast<Display*>(mDisplay);
  if (!dpy || !mXWindow || !str)
    return false;

  {
    std::lock_guard<std::mutex> lock(mClipMutex);
    mClipText.assign(str);
  }

  const Atom xaClipboard = InternAtomCached(dpy, "CLIPBOARD");
  XSetSelectionOwner(dpy, xaClipboard, static_cast<Window>(mXWindow), CurrentTime);
  XFlush(dpy);

  return XGetSelectionOwner(dpy, xaClipboard) == static_cast<Window>(mXWindow);
}

void IGraphicsLinux::ReadClipboardReply(void* pEvent)
{
  Display* dpy = static_cast<Display*>(mDisplay);
  XEvent& ev = *static_cast<XEvent*>(pEvent);

  {
    std::lock_guard<std::mutex> lock(mClipMutex);
    mClipReplyDone = true;
  }

  if (ev.xselection.property == None || !mClipWindow)
    return;

  // Read offset by offset until the owner reports nothing left: a single
  // 65536-unit request caps the clipboard at 256 KiB, which a long text paste
  // can exceed. Still no INCR negotiation - the owner wrote the whole property
  // at once, so the offsets are stable between reads.
  std::string text;
  long offset = 0;
  for (;;)
  {
    Atom actualType = None;
    int actualFormat = 0;
    unsigned long nItems = 0, bytesAfter = 0;
    unsigned char* data = nullptr;

    const Status ok = XGetWindowProperty(dpy, static_cast<Window>(mClipWindow), ev.xselection.property, offset, 65536,
                                         False, AnyPropertyType, &actualType, &actualFormat, &nItems, &bytesAfter,
                                         &data);
    if (ok != Success)
      break;
    if (data)
    {
      const unsigned long bytes = nItems * (static_cast<unsigned long>(actualFormat) / 8);
      text.append(reinterpret_cast<const char*>(data), bytes);
      XFree(data);
      // The offset is counted in 32-bit units regardless of the property format.
      offset += static_cast<long>((bytes + 3) / 4);
    }
    if (bytesAfter == 0)
      break;
  }

  {
    std::lock_guard<std::mutex> lock(mClipMutex);
    mClipReply = std::move(text);
    mClipReplyDone = true;
  }

  XDeleteProperty(dpy, static_cast<Window>(mClipWindow), ev.xselection.property);
}

bool IGraphicsLinux::GetTextFromClipboard(WDL_String& str)
{
#if defined IGRAPHICS_LINUX_WAYLAND
  if (mWayland)
  {
    str.Set("");
    return mWayland->GetTextFromClipboard(str);
  }
#endif

  Display* dpy = static_cast<Display*>(mDisplay);
  str.Set("");

  if (!dpy)
    return false;

  const Atom xaClipboard = InternAtomCached(dpy, "CLIPBOARD");
  const Atom xaUtf8String = InternAtomCached(dpy, "UTF8_STRING");

  const Window owner = XGetSelectionOwner(dpy, xaClipboard);

  if (owner == None)
    return false;

  if (owner == static_cast<Window>(mXWindow))
  {
    str.Set(mClipText.c_str());
    return !mClipText.empty();
  }

  // Request the conversion on a scratch window: the answer arrives as an event, which
  // the UI thread routes to ReadClipboardReply(). Calling this from the UI thread pumps
  // the reply inline; from any other thread the UI thread does it, so nothing deadlocks.
  const Window scratch = XCreateSimpleWindow(dpy, static_cast<Window>(mRootWindow), 0, 0, 1, 1, 0, 0, 0);
  if (scratch == None)
    return false;

  const Atom property = InternAtomCached(dpy, "IPLUG2_CLIPBOARD_TMP");

  {
    std::lock_guard<std::mutex> lock(mClipMutex);
    mClipReply.clear();
    mClipReplyDone = false;
    mClipWindow = static_cast<unsigned long>(scratch);
  }

  XConvertSelection(dpy, xaClipboard, xaUtf8String, property, scratch, CurrentTime);
  XFlush(dpy);

  const bool onUIThread = mUIThreadRun && mUIThread.get_id() == std::this_thread::get_id();

  for (int attempt = 0; attempt < 40 && !mClipReplyDone; ++attempt)
  {
    if (onUIThread)
      PumpEvents();
    else
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  bool retryWithLegacy = false;
  {
    std::lock_guard<std::mutex> lock(mClipMutex);
    // The owner may only offer STRING; retry once with the legacy target.
    retryWithLegacy = mClipReplyDone && mClipReply.empty();
    mClipReplyDone = mClipReplyDone && !mClipReply.empty();
  }
  if (retryWithLegacy)
  {
    XConvertSelection(dpy, xaClipboard, XA_STRING, property, scratch, CurrentTime);
    XFlush(dpy);

    for (int attempt = 0; attempt < 20 && !mClipReplyDone; ++attempt)
    {
      if (onUIThread)
        PumpEvents();
      else
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  XDestroyWindow(dpy, scratch);
  XFlush(dpy);

  bool got = false;
  std::string reply;
  {
    std::lock_guard<std::mutex> lock(mClipMutex);
    mClipWindow = 0;
    got = !mClipReply.empty();
    reply = std::move(mClipReply);
  }

  str.Set(reply.c_str());

  return got;
}

bool IGraphicsLinux::SetFilePathInClipboard(const char* path)
{
  // X11 has no separate "file drop" clipboard: text is what paste targets expect.
  return SetTextInClipboard(path);
}

// MARK: - Fonts

namespace {

/** Loads a font from a file on disk, picking the face that matches a style name. */
class LinuxFileFont final : public PlatformFont
{
public:
  LinuxFileFont(const char* path, const char* styleName)
  : PlatformFont(false), mPath(path ? path : ""), mStyleName(styleName && *styleName ? styleName : "")
  {
  }

  IFontDataPtr GetFontData() override
  {
    IFontDataPtr fontData(new IFontData());

    FILE* fp = fopen(mPath.Get(), "rb");
    if (!fp)
    {
      DBGMSG("IGraphicsLinux: cannot open font file '%s'\n", mPath.Get());
      return fontData;
    }

    fseek(fp, 0, SEEK_END);
    const int size = static_cast<int>(ftell(fp));
    fseek(fp, 0, SEEK_SET);

    fontData = std::make_unique<IFontData>(size);

    if (!fontData->GetSize())
    {
      fclose(fp);
      return fontData;
    }

    const size_t readSize = fread(fontData->Get(), 1, static_cast<size_t>(fontData->GetSize()), fp);
    fclose(fp);

    if (!readSize || readSize != static_cast<size_t>(fontData->GetSize()))
      return fontData;

    int faceIdx = GetFaceIdx(fontData->Get(), fontData->GetSize(), mStyleName.Get());
    if (faceIdx < 0 && mStyleName.GetLength())
      faceIdx = GetFaceIdx(fontData->Get(), fontData->GetSize(), ""); // fall back to the first face

    if (faceIdx >= 0)
      fontData->SetFaceIdx(faceIdx);

    return fontData;
  }

private:
  WDL_String mPath;
  WDL_String mStyleName;
};

/** Keeps a copy of font data handed to the graphics class. */
class LinuxMemoryFont final : public PlatformFont
{
public:
  LinuxMemoryFont(const void* pData, int dataSize)
  : PlatformFont(false)
  {
    if (pData && dataSize > 0)
      mData.Set(static_cast<const uint8_t*>(pData), dataSize);
  }

  IFontDataPtr GetFontData() override
  {
    if (!mData.GetSize())
      return IFontDataPtr(new IFontData());

    return IFontDataPtr(new IFontData(mData.Get(), mData.GetSize(), 0));
  }

private:
  WDL_TypedBuf<uint8_t> mData;
};

} // namespace

PlatformFontPtr IGraphicsLinux::LoadPlatformFont(const char* fontID, const char* fileNameOrResID)
{
  WDL_String fullPath;
  const EResourceLocation location = LocateResource(fileNameOrResID, "ttf", fullPath, GetBundleID(), nullptr, nullptr);

  if (location == EResourceLocation::kNotFound)
  {
    DBGMSG("IGraphicsLinux: font resource '%s' was not found\n", fileNameOrResID ? fileNameOrResID : "");
    return nullptr;
  }

  return PlatformFontPtr(new LinuxFileFont(fullPath.Get(), nullptr));
}

PlatformFontPtr IGraphicsLinux::LoadPlatformFont(const char* fontID, const char* fontName, ETextStyle style)
{
  WDL_String path;
  if (!fontName || !*fontName || !FindSystemFontFile(fontName, style, path))
  {
    DBGMSG("IGraphicsLinux: system font '%s' could not be located\n", fontName ? fontName : "");
    return nullptr;
  }

  const char* styleName = style == ETextStyle::Bold ? "Bold" : style == ETextStyle::Italic ? "Italic" : "";

  return PlatformFontPtr(new LinuxFileFont(path.Get(), styleName));
}

PlatformFontPtr IGraphicsLinux::LoadPlatformFont(const char* fontID, void* pData, int dataSize)
{
  return PlatformFontPtr(new LinuxMemoryFont(pData, dataSize));
}

void IGraphicsLinux::CachePlatformFont(const char* fontID, const PlatformFontPtr& font)
{
  // NanoVG keeps its own glyph atlas and iPlug 2 already caches the IFontData, so there
  // is nothing platform specific to hold on to.
}

// MARK: - Platform widgets

IPopupMenu* IGraphicsLinux::CreatePlatformPopupMenu(IPopupMenu& menu, const IRECT bounds, bool& isAsync)
{
  // There is no native X11 menu worth embedding in a plug-in window, so menus are drawn by
  // iPlug 2's in-app popup control with NanoVG (same look as the macOS/Windows menus).
  if (!GetPopupMenuControl())
    AttachPopupMenuControl();

  IPopupMenuControl* pPopupControl = GetPopupMenuControl();
  if (!pPopupControl)
    return nullptr;

  isAsync = true; // the value is applied when the user picks an item

  pPopupControl->CreatePopupMenu(menu, bounds);

  return nullptr;
}

void IGraphicsLinux::CreatePlatformTextEntry(int paramIdx, const IText& text, const IRECT& bounds, int length, const char* str)
{
  // VoLum attaches iPlug 2's in-app ITextEntryControl, so this is not reached in practice.
  DBGMSG("IGraphicsLinux::CreatePlatformTextEntry is not implemented on Linux yet\n");
}

END_IGRAPHICS_NAMESPACE
END_IPLUG_NAMESPACE
