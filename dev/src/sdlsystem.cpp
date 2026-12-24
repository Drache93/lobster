// Copyright 2014 Wouter van Oortmerssen. All rights reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "lobster/stdafx.h"

#include "lobster/vmdata.h"
#include "lobster/sdlincludes.h"
#include "lobster/sdlinterface.h"
#include "lobster/glinterface.h"

#include <deque>

#ifdef _WIN32
    #define VC_EXTRALEAN
    #define WIN32_LEAN_AND_MEAN
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#endif

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

// Hands the frame back to the browser until it next paints, so a frame is drawn once for each the
// screen shows. emscripten_sleep(0) is a timer: frames came at their own pace, some drawn and never
// shown and the rest shown unevenly, so motion stuttered and a slow GPU did work for nothing (worst
// in Firefox on Windows). A hidden tab has no paints, so the program waits there rather than spin.
EM_ASYNC_JS(void, WaitForBrowserPaint, (), {
    await new Promise(resolve => requestAnimationFrame(resolve));
});
#endif

#ifdef _MSC_VER
  #pragma warning(push)
  #pragma warning(disable: 4244)
#endif
#include "stb/stb_image_write.h"
#include "stb/stb_image_resize2.h"
#ifdef _MSC_VER
  #pragma warning(pop)
#endif

static bool has_display = true;
bool SDLHasDisplay() { return has_display; }

SDL_Window *_sdl_window = nullptr;
SDL_GLContext _sdl_context = nullptr;

SDL_Window *_sdl_debugger_window = nullptr;
SDL_GLContext _sdl_debugger_context = nullptr;


/*
// FIXME: document this, especially the ones containing spaces.

mouse1 mouse2 mouse3...
backspace tab clear return pause escape space delete
! " # $ & ' ( ) * + , - . / 0 1 2 3 4 5 6 7 8 9 : ; < = > ? @ [ \ ] ^ _ `
a b c d e f g h i j k l m n o p q r s t u v w x y z
keypad 0 keypad 1 keypad 2 keypad 3 keypad 4 keypad 5 keypad 6 keypad 7 keypad 8 keypad 9
keypad . keypad / keypad * keypad - keypad +
enter equals up down right left insert home end page up page down
f1 f2 f3 f4 f5 f6 f7 f8 f9 f10 f11 f12 f13 f14 f15
numlock caps lock scroll lock right shift left shift right ctrl left ctrl right alt left alt
right meta left meta left super right super alt gr compose help printscreen sys req break

The above are virtual keys, i.e. "w" will trigger only exactly for a key with "w" on it,
and thus may have different locations depending on the keyboard layout.

We also support key names but prefixed with scancode_, for example scancode_w
corresponds to the key that has "w" on it on a standard US keyboard, but will
correspond to the "z" key on an AZERTY keyboard. This is useful if you want
controls like WASD to always be in the same location on any keyboard type.
You can map these scancode keys to virtual keys using gl.user_key, such
that you can show an AZERTY user to press "z" to move forward :)

For controllers (all starting with controller_):

a b x y back guide start leftstick rightstick leftshoulder rightshoulder
dpup dpdown dpleft dpright misc1 paddle1 paddle2 paddle3 paddle4 touchpad

joy0 and up give raw joystick values with no mapping.
*/


struct KeyState {
    int64_t frames_down = 0;
    int64_t frames_up = 2;  // Unpressed at initialization: has been up for more than 1 frame.
    bool repeat = false;

    double lasttime[2] = { -1, -1 };
    double2 lastpos[2] = { double2(-1, -1), double2(-1, -1) };

    void Reset() {
        frames_down = 0;
        frames_up = 2;
        repeat = false;
    }

    void Set(bool on) {
        if (on) {
            frames_down = 1;
            if (frames_up > 1) frames_up = 0;  // Not in this frame, so turn off.
        } else {
            frames_up = 1;
            if (frames_down > 1) frames_down = 0;  // Not in this frame, so turn off.
        }
    }

    void FrameAdvance() {
        if (frames_up) {
            frames_up++;
            frames_down = 0;  // In case it was down+up last frame.
        }
        if (frames_down) {
            frames_down++;
            // This situation doesn't occur, a single frame up+down will get interpreted as down+up above.
            // Hopefully that will be much more rare than single frame down+up :)
            assert(!frames_up);
        }
        repeat = false;
    }

    pair<int64_t, int64_t> State() {
        return { frames_down, frames_up };
    }

    pair<int64_t, int64_t> Prev() {
        return { std::max(int64_t(0), frames_down - 1),
                 std::max(int64_t(0), frames_up - 1) };
    }
};

map<string, KeyState, less<>> keymap;

TextInput textinput;

int mousewheeldelta = 0;

int skipmousemotion = 3;

double frametime = 1.0f / 60.0f, lasttime = 0;
uint64_t timefreq = 0, timestart = 0;
int frames = 0;
vector<float> frametimelog;
double target_frametime = 0.001;
static double fixed_frametime = 0.0;
static double fixed_frame_pace = 0.0;
double last_sleep = 0.0;
// How far a long sleep has run over lately (seconds), see FrameSleep.
double sleep_overshoot = 0.001;

int2 screensize = int2_0;
double2 inputscale = double2(1.0);

bool fullscreen = false;
bool cursor = true;
int cursorx = 0, cursory = 0;
bool landscape = true;
bool minimized = false;
bool noninteractivetestmode = false;
int noninteractivetestframes = 1;
bool startinbackground = false;

const int MAXAXES = 16;
float joyaxes[MAXAXES] = { 0 };
float controller_axes[SDL_GAMEPAD_AXIS_COUNT] = { 0 };

struct Finger {
    SDL_FingerID id;
    double2 mousepos;
    double2 mousedelta;
    bool used;

    Finger() : id(0), mousepos(-1.0), mousedelta(0.0), used(false) {};
};

const int MAXFINGERS = 10;
Finger fingers[MAXFINGERS];

auto scancode_prefix = string_view("scancode_");
map<string, string, less<>> scancode_lookup;

void updatebutton(string &name, bool on, int posfinger, bool repeat) {
    auto &ks = keymap[name];
    if (!repeat) {
        ks.Set(on);
        ks.lasttime[on] = lasttime;
        ks.lastpos[on] = fingers[posfinger].mousepos;
    }
    ks.repeat = repeat;
}

void updatemousebutton(int button, int finger, bool on) {
    string name = "mouse";
    name += '0' + (char)button;
    if (finger) name += '0' + (char)finger;
    updatebutton(name, on, finger, false);
}

void clearfingers(bool delta) {
    for (auto &f : fingers) (delta ? f.mousedelta : f.mousepos) = double2(0.0);
}

int findfinger(SDL_FingerID id, bool remove) {
    for (auto &f : fingers) if (f.id == id && f.used) {
        if (remove) {
            // would be more correct to clear mouse position here, but that doesn't work with delayed touch..
            // would have to delay it too
            f.used = false;
        }
        return int(&f - fingers);
    }
    if (remove) return MAXFINGERS - 1; // FIXME: this is masking a bug...
    assert(!remove);
    for (auto &f : fingers) if (!f.used) {
        f.id = id;
        f.used = true;
        return int(&f - fingers);
    }
    assert(0);
    return 0;
}

const double2 &GetFinger(int i, bool delta) {
    auto &f = fingers[max(min(i, MAXFINGERS - 1), 0)];
    return delta ? f.mousedelta : f.mousepos;
}

float GetJoyAxis(int i) {
    return joyaxes[max(min(i, MAXAXES - 1), 0)];
}

float GetControllerAxis(int i) {
    return controller_axes[max(min(i, SDL_GAMEPAD_AXIS_COUNT - 1), 0)];
}

int updatedragpos(SDL_TouchFingerEvent &e, Uint32 et) {
    int j = findfinger(e.fingerID, et == SDL_EVENT_FINGER_UP);
    auto &f = fingers[j];
    f.mousepos = double2(e.x, e.y) * double2(screensize) * inputscale;
    f.mousedelta += double2(e.dx, e.dy) * double2(screensize);
    return j;
}

string dropped_file;
string &GetDroppedFile() { return dropped_file; }

string SDLError(const char *msg) {
    string s = string_view(msg) + ": " + SDL_GetError();
    LOG_WARN(s);
    SDLShutdown();
    return s;
}

bool SDLHandleAppEvents(void * /*userdata*/, SDL_Event *event) {
    // NOTE: This function only called on mobile devices it appears.
    switch (event->type) {
        case SDL_EVENT_TERMINATING:
            /* Terminate the app.
             Shut everything down before returning from this function.
             */
            return false;
        case SDL_EVENT_LOW_MEMORY:
            /* You will get this when your app is paused and iOS wants more memory.
             Release as much memory as possible.
             */
            return false;
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
            LOG_DEBUG("SDL_EVENT_WILL_ENTER_BACKGROUND");
            minimized = true;
            /* Prepare your app to go into the background.  Stop loops, etc.
             This gets called when the user hits the home button, or gets a call.
             */
            return false;
        case SDL_EVENT_DID_ENTER_BACKGROUND:
            LOG_DEBUG("SDL_EVENT_DID_ENTER_BACKGROUND");
            /* This will get called if the user accepted whatever sent your app to the background.
             If the user got a phone call and canceled it,
             you'll instead get an SDL_APP_DIDENTERFOREGROUND event and restart your loops.
             When you get this, you have 5 seconds to save all your state or the app will be terminated.
             Your app is NOT active at this point.
             */
            return false;
        case SDL_EVENT_WILL_ENTER_FOREGROUND:
            LOG_DEBUG("SDL_EVENT_WILL_ENTER_FOREGROUND");
            /* This call happens when your app is coming back to the foreground.
             Restore all your state here.
             */
            return false;
        case SDL_EVENT_DID_ENTER_FOREGROUND:
            LOG_DEBUG("SDL_EVENT_DID_ENTER_FOREGROUND");
            /* Restart your loops here.
             Your app is interactive and getting CPU again.
             */
            minimized = false;
            return false;
        default:
            /* No special processing, add it to the event queue */
            return true;
    }
}

const int2 &GetScreenSize() { return screensize; }

void ScreenSizeChanged() {
    if (!has_display) return;
    // These two will generally be the same on Win/Lin because we use SDL_WINDOW_HIGH_PIXEL_DENSITY,
    // though on Mac they will typically still have a 2.0 ratio.
    int2 inputsize = int2_0;
    SDL_GetWindowSize(_sdl_window, &inputsize.x, &inputsize.y);
    SDL_GetWindowSizeInPixels(_sdl_window, &screensize.x, &screensize.y);
    inputscale = double2(screensize) / double2(inputsize);
}

SDL_Gamepad *find_controller() {
    int count;
    auto *joystick_ids = SDL_GetJoysticks(&count);
    for (int i = 0; i < count; i++) {
        if (SDL_IsGamepad(joystick_ids[i])) {
            return SDL_OpenGamepad(joystick_ids[i]);
        }
    }
    return nullptr;
}
SDL_Gamepad *controller = nullptr;

#ifdef PLATFORM_ES3
int gl_major = 3, gl_minor = 0;
#else
int gl_major = 3, gl_minor = 2;
string glslversion = "150";
#endif
void SDLRequireGLVersion(int major, int minor) {
    #ifdef PLATFORM_WINNIX
        gl_major = major;
        gl_minor = minor;
        glslversion = cat(major, minor, "0");
    #endif
};

int2 DPIAwareScreenSize(int2 desired_screensize) {
    float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (scale == 0.f) {
        LOG_ERROR("SDL_GetDisplayContentScale: ", SDL_GetError());
        scale = 1.f;
    }
    return int2(float2(desired_screensize) * scale);
}

string SDLInit(string_view_nt title, const int2 &desired_screensize, InitFlags flags, int samples) {
    #ifndef PLATFORM_WINNIX
        if (flags & INIT_HEADLESS) return "Headless graphics currently requires Windows or Linux";
    #endif
    has_display = !(flags & INIT_HEADLESS);
    if (!has_display) {
        // Audio may have started before gl.window selected headless mode.
        SDLSoundClose();
        StopTextToSpeech();
    }
    SetFixedFrameTime(0.0, 0.0);
    MakeDPIAware();
    if (has_display) TextToSpeechInit();  // Before SDL_Init because COINITBASE_MULTITHREADED
    // SDL_SetMainReady();
    if (!SDL_Init(has_display ? SDL_INIT_VIDEO : SDL_INIT_EVENTS)) {
        return SDLError("Unable to initialize SDL");
    }

    SDL_SetEventFilter(SDLHandleAppEvents, nullptr);

    LOG_INFO("SDL initialized...");

    SDL_SetLogPriorities(SDL_LOG_PRIORITY_WARN);

    if (has_display) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, gl_major);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, gl_minor);
        #ifdef PLATFORM_ES3
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        #else
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
            #if defined(__APPLE__) || defined(_WIN32)
                SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, samples > 1);
                SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, samples);
            #endif
        #endif

        //SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);      // set this if we're in 2D mode for speed on mobile?
        SDL_GL_SetAttribute(SDL_GL_RETAINED_BACKING, 1);    // because we redraw the screen each frame
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        #ifndef __EMSCRIPTEN__ // FIXME: https://github.com/emscripten-ports/SDL2/issues/86
            if (flags & INIT_LINEAR_COLOR) SDL_GL_SetAttribute(SDL_GL_FRAMEBUFFER_SRGB_CAPABLE, 1);
        #endif

        #ifdef _DEBUG
            // Hopefully get some more validation out of OpenGL.
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_DEBUG_FLAG);
        #endif

        if (startinbackground) {
            // Both this and the SetWindowPos below are needed: the hint stops the window from
            // taking focus when shown, but it would still appear on top of everything.
            SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
        }

        LOG_INFO("SDL about to figure out display mode...");

        // FIXME: for emscripten, this picks screen size, not browser window size, and doesn't resize.
        #ifdef PLATFORM_ES3
            landscape = desired_screensize.x >= desired_screensize.y;
            int display_mode_count;
            SDL_DisplayMode **modes =
                SDL_GetFullscreenDisplayModes(SDL_GetPrimaryDisplay(), &display_mode_count);
            screensize = int2(320, 200);
            for (int i = 0; i < display_mode_count; i++) {
                SDL_DisplayMode *mode = modes[i];
                LOG_INFO("mode: ", mode->w, " ", mode->h);
                if (landscape ? mode->w > screensize.x : mode->h > screensize.y) {
                    screensize = int2(mode->w, mode->h);
                }
            }
            LOG_INFO("chosen resolution: ", screensize.x, " ", screensize.y);
            LOG_INFO("SDL about to create window...");
            auto wflags = SDL_WINDOW_OPENGL | SDL_WINDOW_BORDERLESS;
            #ifdef __EMSCRIPTEN__
                wflags |= SDL_WINDOW_RESIZABLE;
                // The page can ask for the screen's own pixels (a Retina screen's twice as many) by setting this
                // environment variable before the program starts: sharper, but more pixels to draw each frame.
                if (SDL_GetHintBoolean("LOBSTER_WEB_HIGH_DPI", false)) wflags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
            #endif
            _sdl_window = SDL_CreateWindow(title.c_str(), screensize.x, screensize.y, wflags);
            LOG_INFO(_sdl_window ? "SDL window passed..." : "SDL window FAILED...");
            if (landscape) SDL_SetHint("SDL_HINT_ORIENTATIONS", "LandscapeLeft LandscapeRight");
        #else
            screensize = DPIAwareScreenSize(desired_screensize);
            // STARTUP-TIME-COST: 0.16 sec.
            _sdl_window = SDL_CreateWindow(
                title.c_str(), screensize.x, screensize.y,
                SDL_WINDOW_OPENGL | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                    (flags & INIT_NO_RESIZABLE ? 0 : SDL_WINDOW_RESIZABLE) |
                    (flags & INIT_BORDERLESS ? SDL_WINDOW_BORDERLESS : 0) |
                    (flags & INIT_MAXIMIZED ? SDL_WINDOW_MAXIMIZED : 0));
            SDLSetFullscreen(flags);
        #endif
        ScreenSizeChanged();
        LOG_INFO("obtained resolution: ", screensize.x, " ", screensize.y);

        if (!_sdl_window)
            return SDLError("Unable to create window");

        LOG_INFO("SDL window opened...");


        _sdl_context = SDL_GL_CreateContext(_sdl_window);
        LOG_INFO(_sdl_context ? "SDL context passed..." : "SDL context FAILED...");
        if (!_sdl_context) return SDLError("Unable to create OpenGL context");

        LOG_INFO("SDL OpenGL context created...");

        #ifndef __IOS__
            if (flags & INIT_NO_VSYNC) {
                SDL_GL_SetSwapInterval(0);
            } else if (flags & INIT_FIXED_VSYNC) {
                SDL_GL_SetSwapInterval(1);
            } else {
                // By default, attempt adaptive vsync, which may fail.
                if (!SDL_GL_SetSwapInterval(-1)) {
                    // Fall back on regular vsync.
                    SDL_GL_SetSwapInterval(1);
                }
            }
        #endif
    } else {
        // Preserve logical dimensions and frame/input state without a video device.
        screensize = max(desired_screensize, int2_1);
        inputscale = double2(1);
        LOG_INFO("SDL headless: no window or OpenGL context");
    }

    auto gl_err = OpenGLInit(samples, flags & INIT_LINEAR_COLOR);

    // STARTUP-TIME-COST: 0.08 sec. (due to controller, not joystick)
    if (has_display && SDL_InitSubSystem(SDL_INIT_JOYSTICK) && SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        SDL_JoystickEventsEnabled();
        SDL_UpdateJoysticks();
        int count;
        auto *joystick_ids = SDL_GetJoysticks(&count);
        for(int i = 0; i < count; i++) {
            SDL_Joystick *joy = SDL_OpenJoystick(joystick_ids[i]);
            if (joy) {
                LOG_INFO("Detected joystick: ", SDL_GetJoystickNameForID(joystick_ids[i]), " (",
                                    SDL_GetNumJoystickAxes(joy), " axes, ",
                                    SDL_GetNumJoystickButtons(joy), " buttons, ",
                                    SDL_GetNumJoystickBalls(joy), " balls, ",
                                    SDL_GetNumJoystickHats(joy), " hats)");
            };
        };
        controller = find_controller();
    }

    timestart = SDL_GetPerformanceCounter();
    timefreq = SDL_GetPerformanceFrequency();

    lasttime = -0.02f;    // ensure first frame doesn't get a crazy delta

    #ifdef _WIN32
        if (has_display && startinbackground) {
            auto hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(_sdl_window),
                                                     SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
            if (hwnd) {
                SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
        }
    #endif

    return gl_err;
}

void SDLSetFullscreen(InitFlags flags) {
    if (!has_display) return;
    bool fs = false;
    if (flags & INIT_FULLSCREEN) {
        if (flags & INIT_NATIVE) {
            // If you switch to fullscreen you get some random display mode that is not the
            // native res? So we have to find the native res first.
            // It is weird that we have to do this, because SDL_CreateWindow called with
            // SDL_WINDOW_FULLSCREEN automatically uses desktop res and hz, but
            // SDL_SetWindowFullscreen doesn't??
            SDL_DisplayID display_in_use = 0;  // Only using first display
            int display_mode_count;
            SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(display_in_use, &display_mode_count);
            if (display_mode_count < 1) return;
            // Get destop mode, since we want to prefer the hz of it if possible.
            const SDL_DisplayMode *desktop_mode = SDL_GetDesktopDisplayMode(display_in_use);
            SDL_DisplayMode *bestdm = nullptr;
            int bestres = 0;
            for (int i = 0; i < display_mode_count; ++i) {
                SDL_DisplayMode *dm = modes[i];
                int res = dm->w * dm->h;
                // TODO: allow caller to specify hz? Fallback on other hz if none equal?
                if (res > bestres && dm->refresh_rate == desktop_mode->refresh_rate) {
                    bestres = res;
                    bestdm = dm;
                }
            }
            if (bestres) {
                // Set desired fullscreen res to highest res we found.
                SDL_SetWindowFullscreenMode(_sdl_window, bestdm);
                fs = true;
            } else {
                // Didn't find any mode (unlikely)? Fallback to desktop fullscreen.
                fs = true;
            }
        } else {
            fs = true;
        }
    } else {
        if (flags & INIT_MAXIMIZED) {
            SDL_MaximizeWindow(_sdl_window);
            fs = false;
        }
    }
    SDL_SetWindowFullscreen(_sdl_window, fs);
}

void SDLSetWindowSize(int2 size) {
    if (!has_display) {
        screensize = max(size, int2_1);
        return;
    }
    if (!_sdl_window) return;
    //size = DPIAwareScreenSize(size);
    SDL_SetWindowSize(_sdl_window, size.x, size.y);
    ScreenSizeChanged();
}

string SDLDebuggerWindow() {
    if (!has_display) return "The graphical debugger is unavailable in headless mode";
    #ifdef PLATFORM_ES3
        return "Can\'t open debugger window on non-desktop platform";
    #endif
    if (!_sdl_debugger_context) {
        _sdl_debugger_window = SDL_CreateWindow(
            "Lobster Debugger", 600, 800,
            SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
        if (!_sdl_debugger_window)
            return "Debugger SDL_CreateWindow fail";
        _sdl_debugger_context = SDL_GL_CreateContext(_sdl_debugger_window);
        if (!_sdl_debugger_context)
            return "Debugger SDL_GL_CreateContext fail";
        return OpenGLInit(1, true);
    } else {
        SDL_GL_MakeCurrent(_sdl_debugger_window, _sdl_debugger_context);
        return {};
    }
}

void SDLDebuggerOff() {
    SDL_GL_MakeCurrent(_sdl_window, _sdl_context);
    // Reset since we may have interrupted a user interaction.
    for (auto &it : keymap) it.second.Reset();
}

bool SDLDebuggerFrame() {
    #ifndef __EMSCRIPTEN__
        SDL_GL_SwapWindow(_sdl_debugger_window);
    #endif
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        extern pair<bool, bool> IMGUIEvent(SDL_Event *event);
        IMGUIEvent(&event);
        switch (event.type) {
            case SDL_EVENT_QUIT:
                return true;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                return true;
        }
    }
    return false;
}

double GetSeconds() { return (double)(SDL_GetPerformanceCounter() - timestart) / (double)timefreq; }

void SDLShutdown() {
    // FIXME: SDL gives ERROR: wglMakeCurrent(): The handle is invalid. upon SDL_GL_DeleteContext
    if (_sdl_context) {
        //SDL_GL_DeleteContext(_sdl_context);
        _sdl_context = nullptr;
    }
    if (_sdl_window) {
        SDL_DestroyWindow(_sdl_window);
        _sdl_window = nullptr;
    }
    if (_sdl_debugger_context) {
        //SDL_GL_DeleteContext(_sdl_debugger_context);
        _sdl_debugger_context = nullptr;
    }
    if (_sdl_debugger_window) {
        SDL_DestroyWindow(_sdl_debugger_window);
        _sdl_debugger_window = nullptr;
    }

    SDL_Quit();
}

vector<float> &SDLGetFrameTimeLog() { return frametimelog; }

float SDLGetRollingAverage(size_t n) {
    if (frametimelog.empty()) return 0.0f;
    n = std::max((size_t)1, std::min(frametimelog.size(), n));
    float sum = 0.0f;
    for (size_t i = 0; i < n; i++) {
        sum += frametimelog[frametimelog.size() - n + i];
    }
    return sum / n;
}

void SetTargetFrameTime(double ft) { target_frametime = ft; }
void SetFixedFrameTime(double ft, double pace) {
    fixed_frametime = ft;
    fixed_frame_pace = pace;
}

void NameToLower(string &name) {
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
}

// Sleeps for secs as one long sleep, then SDL_DelayPrecise for the last of it. SDL_DelayPrecise
// on its own sleeps in 1 ms steps, which wakes the CPU about a thousand times a second while a
// frame cap waits. The long sleep stops short by what such sleeps have overshot lately (the OS
// may coalesce timers, by more the longer the sleep).
void FrameSleep(double secs) {
    auto start = GetSeconds();
    auto first = secs - sleep_overshoot - 0.0005;
    if (first > 0.0) {
        SDL_DelayNS((uint64_t)(first * 1000000000.0));
        auto over = GetSeconds() - start - first;
        sleep_overshoot = max(over, sleep_overshoot * 0.99);
    }
    auto left = secs - (GetSeconds() - start);
    if (left > 0.0) SDL_DelayPrecise((uint64_t)(left * 1000000000.0));
}

// The input feed: a program run with LOBSTER_INPUT_FEED=<file> takes keys, mouse, a gamepad and
// screenshots from the lines another program appends to that file, through the same events real
// devices send, so a test or an agent can play a window it doesn't own the keyboard or mouse of
// (a headless display, another person's machine) and the program needs no code for it. With
// LOBSTER_INPUT_LOG=<file>, each line done is appended there with the frame it was done in, so
// the writer knows when its input has landed. One command a line:
//   frames <n>            do the next lines n frames later
//   key <name> down|up    a key, by its SDL name (a, space, escape, return, left shift, f1)
//   text <utf-8>          typed text (the rest of the line)
//   move <x> <y>          the mouse to this pixel of the window
//   button <n> down|up    a mouse button (1 left, 2 middle, 3 right)
//   wheel <notches>       the mouse wheel (up is positive)
//   pad on|off            plug in (or pull out) a gamepad
//   pad <name> down|up    a gamepad button, by its SDL name (a, b, x, y, start, back, dpup, leftshoulder)
//   axis <i> <value>      a gamepad axis (leftx lefty rightx righty: -1 to 1, the triggers 4 and 5: 0 to 1)
//   shot <file.png>       a screenshot of the next frame drawn
//   say <text>            nothing, only the line in the log
static struct InputFeed {
    bool checked = false;
    FILE *in = nullptr;
    FILE *log = nullptr;
    string partial;
    std::deque<string> lines;
    int wait_until = 0;
    vector<string> shots;
    SDL_JoystickID pad_id = 0;
    SDL_Joystick *pad = nullptr;
} feed;

static void FeedLog(string_view what) {
    if (!feed.log) return;
    auto s = cat("frame ", frames, ": ", what, "\n");
    fwrite(s.data(), 1, s.size(), feed.log);
    fflush(feed.log);
}

static void FeedPadOff() {
    if (!feed.pad) return;
    SDL_CloseJoystick(feed.pad);
    SDL_DetachVirtualJoystick(feed.pad_id);
    feed.pad = nullptr;
    feed.pad_id = 0;
}

static string FeedDo(const string &line) {
    std::istringstream ss(line);
    string cmd;
    ss >> cmd;
    string rest;
    std::getline(ss >> std::ws, rest);
    auto words = [&]() {
        vector<string> w;
        std::istringstream rs(rest);
        string x;
        while (rs >> x) w.push_back(x);
        return w;
    };
    auto updown = [](const string &s, bool &down) {
        if (s == "down") { down = true; return true; }
        if (s == "up") { down = false; return true; }
        return false;
    };
    auto window_id = _sdl_window ? SDL_GetWindowID(_sdl_window) : 0;
    if (cmd.empty() || cmd[0] == '#' || cmd == "say") return "";
    if (cmd == "frames") {
        feed.wait_until = frames + std::max(0, atoi(rest.c_str()));
        return "";
    }
    if (cmd == "shot") {
        if (rest.empty()) return "shot needs a file";
        feed.shots.push_back(rest);
        return "";
    }
    if (cmd == "text") {
        textinput.text += rest;
        return "";
    }
    auto w = words();
    if (cmd == "key") {
        bool down;
        // The name is all but the last word, which may have spaces in it (left shift).
        if (w.size() < 2 || !updown(w.back(), down)) return "key <name> down|up";
        string name;
        for (size_t i = 0; i + 1 < w.size(); i++) name += (i ? " " : "") + w[i];
        auto key = SDL_GetKeyFromName(name.c_str());
        if (key == SDLK_UNKNOWN) return "no key called " + name;
        SDL_Event e;
        SDL_zero(e);
        e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.key.timestamp = SDL_GetTicksNS();
        e.key.windowID = window_id;
        e.key.key = key;
        e.key.scancode = SDL_GetScancodeFromKey(key, nullptr);
        e.key.down = down;
        SDL_PushEvent(&e);
        return "";
    }
    if (cmd == "move") {
        if (w.size() != 2) return "move <x> <y>";
        auto p = double2(atof(w[0].c_str()), atof(w[1].c_str())) / inputscale;
        auto was = fingers[0].mousepos / inputscale;
        SDL_Event e;
        SDL_zero(e);
        e.type = SDL_EVENT_MOUSE_MOTION;
        e.motion.timestamp = SDL_GetTicksNS();
        e.motion.windowID = window_id;
        e.motion.x = (float)p.x;
        e.motion.y = (float)p.y;
        e.motion.xrel = was.x < 0 ? 0.0f : (float)(p.x - was.x);
        e.motion.yrel = was.y < 0 ? 0.0f : (float)(p.y - was.y);
        SDL_PushEvent(&e);
        return "";
    }
    if (cmd == "button") {
        bool down;
        if (w.size() != 2 || !updown(w[1], down)) return "button <n> down|up";
        auto p = fingers[0].mousepos / inputscale;
        SDL_Event e;
        SDL_zero(e);
        e.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        e.button.timestamp = SDL_GetTicksNS();
        e.button.windowID = window_id;
        e.button.button = (Uint8)atoi(w[0].c_str());
        e.button.down = down;
        e.button.clicks = 1;
        e.button.x = (float)std::max(0.0, p.x);
        e.button.y = (float)std::max(0.0, p.y);
        SDL_PushEvent(&e);
        return "";
    }
    if (cmd == "wheel") {
        if (w.size() != 1) return "wheel <notches>";
        SDL_Event e;
        SDL_zero(e);
        e.type = SDL_EVENT_MOUSE_WHEEL;
        e.wheel.timestamp = SDL_GetTicksNS();
        e.wheel.windowID = window_id;
        e.wheel.y = (float)atof(w[0].c_str());
        e.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
        SDL_PushEvent(&e);
        return "";
    }
    if (cmd == "pad") {
        if (w.size() == 1 && w[0] == "off") {
            FeedPadOff();
            return "";
        }
        if (w.size() == 1 && w[0] == "on") {
            if (feed.pad) return "";
            SDL_VirtualJoystickDesc desc;
            SDL_INIT_INTERFACE(&desc);
            desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
            desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
            desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
            desc.name = "Lobster input feed pad";
            feed.pad_id = SDL_AttachVirtualJoystick(&desc);
            if (!feed.pad_id) return cat("no virtual gamepad: ", SDL_GetError());
            feed.pad = SDL_OpenJoystick(feed.pad_id);
            if (!feed.pad) return cat("no virtual gamepad: ", SDL_GetError());
            // A trigger at rest is at the bottom of its range, not the middle.
            SDL_SetJoystickVirtualAxis(feed.pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
            SDL_SetJoystickVirtualAxis(feed.pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
            return "";
        }
        bool down;
        if (w.size() != 2 || !updown(w[1], down)) return "pad on|off, or pad <button> down|up";
        if (!feed.pad) return "no pad: pad on first";
        auto b = SDL_GetGamepadButtonFromString(w[0].c_str());
        if (b == SDL_GAMEPAD_BUTTON_INVALID) return "no pad button called " + w[0];
        SDL_SetJoystickVirtualButton(feed.pad, b, down);
        return "";
    }
    if (cmd == "axis") {
        if (w.size() != 2) return "axis <i> <value>";
        if (!feed.pad) return "no pad: pad on first";
        auto i = atoi(w[0].c_str());
        if (i < 0 || i >= SDL_GAMEPAD_AXIS_COUNT) return "no axis " + w[0];
        auto v = std::clamp(atof(w[1].c_str()), -1.0, 1.0);
        // The triggers' 0 to 1 is the whole range of the joystick axis under them.
        auto raw = i >= SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? v * 65535.0 - 32768.0 : v * 32767.0;
        SDL_SetJoystickVirtualAxis(feed.pad, i, (Sint16)std::clamp(raw, -32768.0, 32767.0));
        return "";
    }
    return "no command " + cmd;
}

// Takes the lines written since the last frame and does those that are due.
static void InputFeedFrame() {
    if (!feed.checked) {
        feed.checked = true;
        auto in = SDL_getenv("LOBSTER_INPUT_FEED");
        if (in && *in) {
            feed.in = fopen(in, "rb");
            if (!feed.in) LOG_ERROR("LOBSTER_INPUT_FEED: can't open ", in);
            auto log = SDL_getenv("LOBSTER_INPUT_LOG");
            if (log && *log) feed.log = fopen(log, "ab");
        }
    }
    if (!feed.in) return;
    char buf[4096];
    clearerr(feed.in);
    for (;;) {
        auto n = fread(buf, 1, sizeof(buf), feed.in);
        if (!n) break;
        feed.partial.append(buf, n);
    }
    for (size_t nl; (nl = feed.partial.find('\n')) != string::npos;) {
        auto line = feed.partial.substr(0, nl);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        feed.lines.push_back(line);
        feed.partial.erase(0, nl + 1);
    }
    while (!feed.lines.empty() && frames >= feed.wait_until) {
        auto line = feed.lines.front();
        feed.lines.pop_front();
        auto err = FeedDo(line);
        FeedLog(err.empty() ? line : cat("error: ", line, ": ", err));
    }
}

// Screenshots asked for are taken of the frame just drawn, before it is shown.
static void InputFeedShots() {
    if (feed.shots.empty()) return;
    for (auto &s : feed.shots) {
        auto ok = ScreenShot(s, int2(0));
        FeedLog(cat(ok ? "shot done: " : "error: shot failed: ", s));
    }
    feed.shots.clear();
}

bool SDLFrame() {
    if (has_display && !minimized) InputFeedShots();
    if (minimized) {
        SDL_Delay(100);  // save CPU/battery
    } else if (has_display) {
        #ifndef __EMSCRIPTEN__
            SDL_GL_SwapWindow(_sdl_window);
            OpenGLPostSwapBuffers();
        #else
            WaitForBrowserPaint();
        #endif
    }

    // Opt-in fixed timing, for headless mode or a window recording a simulation. Simulation
    // receives exactly one fixed step per frame, whatever the frame took: it is stretched to
    // fixed_frame_pace of wall time, which is no stretching at all when that is 0. A slow frame
    // does not cause a catch-up burst. Keep the existing display timing path intact.
    if (fixed_frametime > 0.0) {
        auto remaining = fixed_frame_pace - (GetSeconds() - lasttime);
        if (remaining > 0.0) SDL_DelayPrecise((uint64_t)(remaining * 1000000000.0));
        lasttime = GetSeconds();
        frametime = fixed_frametime;
    } else {
        frametime = GetSeconds() - lasttime;
        lasttime += frametime;
    }
    // Let's not run slower than this, very long pauses can cause animation & gameplay glitches.
    const double minfps = 5.0;
    frametime = min(1.0 / minfps, frametime);
    frames++;
    frametimelog.push_back((float)frametime);
    if (frametimelog.size() > 64) frametimelog.erase(frametimelog.begin());

    // frametime includes the previous sleep, which must be taken off to get at the work done.
    // A frame that did not sleep leaves nothing to take off the next one.
    auto sleep_time = target_frametime - (frametime - last_sleep);
    last_sleep = 0.0;
    if (!fixed_frametime && sleep_time > 0.0) {
        FrameSleep(sleep_time);
        last_sleep = sleep_time;
    }

    for (auto &it : keymap) it.second.FrameAdvance();

    mousewheeldelta = 0;
    clearfingers(true);
    dropped_file.clear();

    if (!cursor) clearfingers(false);

    bool closebutton = false;

    InputFeedFrame();

    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        extern pair<bool, bool> IMGUIEvent(SDL_Event * event);
        auto nomousekeyb = IMGUIEvent(&event);
        switch (event.type) {
            case SDL_EVENT_QUIT:
                closebutton = true;
                break;

            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP: {
                if (nomousekeyb.second) break;
                auto updatebuttonlower = [&](string name) {
                    if (name.empty()) return;
                    NameToLower(name);
                    updatebutton(name, event.key.down, 0, event.key.repeat);
                };
                updatebuttonlower(SDL_GetKeyName(event.key.key));
                updatebuttonlower(scancode_prefix + string(SDL_GetScancodeName(event.key.scancode)));
                break;
            }

            // This #ifdef is needed, because on e.g. OS X we'd otherwise get SDL_EVENT_FINGER_DOWN
            // in addition to SDL_MOUSE_BUTTON_DOWN on laptop touch pads.
            #ifdef PLATFORM_TOUCH

            // FIXME: if we're in cursor==0 mode, only update delta, not position
            case SDL_EVENT_FINGER_DOWN: {
                if (nomousekeyb.first) break;
                int i = updatedragpos(event.tfinger, event.type);
                updatemousebutton(1, i, true);
                break;
            }
            case SDL_EVENT_FINGER_UP: {
                if (nomousekeyb.first) break;
                int i = updatedragpos(event.tfinger, event.type);
                updatemousebutton(1, i, false);
                break;
            }

            case SDL_EVENT_FINGER_MOTION: {
                if (nomousekeyb.first) break;
                updatedragpos(event.tfinger, event.type);
                break;
            }

            #else

            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP: {
                if (nomousekeyb.first) break;
                updatemousebutton(event.button.button, 0, event.button.down);
                if (cursor) {
                    fingers[0].mousepos = double2(event.button.x, event.button.y) * inputscale;
                }
                break;
            }

            case SDL_EVENT_MOUSE_MOTION:
                if (nomousekeyb.first) break;
                fingers[0].mousedelta += double2(event.motion.xrel, event.motion.yrel);
                if (cursor) {
                    fingers[0].mousepos = double2(event.motion.x, event.motion.y) * inputscale;
                } else {
                    //if (skipmousemotion) { skipmousemotion--; break; }
                    //if (event.motion.x == screensize.x / 2 && event.motion.y == screensize.y / 2) break;

                    //auto delta = int3(event.motion.xrel, event.motion.yrel);
                    //fingers[0].mousedelta += delta;

                    //auto delta = int3(event.motion.x, event.motion.y) - screensize / 2;
                    //fingers[0].mousepos -= delta;

                    //SDL_WarpMouseInWindow(_sdl_window, screensize.x / 2, screensize.y / 2);
                }
                break;

            case SDL_EVENT_MOUSE_WHEEL: {
                if (nomousekeyb.first) break;
                if (event.wheel.which == SDL_TOUCH_MOUSEID) break;  // Emulated scrollwheel on touch devices?
                auto y = int(event.wheel.y);  // TODO(SDL3): support floats here?
                #ifdef __EMSCRIPTEN__
                    y = y > 0 ? 1 : -1;  // For some reason, it defaults to 10 / -10 ??
                #endif
                mousewheeldelta += event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -y : y;
                break;
            }

            #endif

            case SDL_EVENT_JOYSTICK_AXIS_MOTION: {
                const int deadzone = 8192;
                if (event.jaxis.axis < MAXAXES) {
                    joyaxes[event.jaxis.axis] = abs(event.jaxis.value) > deadzone ? event.jaxis.value / (float)0x8000 : 0;
                };
                break;
            }

            case SDL_EVENT_JOYSTICK_HAT_MOTION:
                break;

            case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
            case SDL_EVENT_JOYSTICK_BUTTON_UP: {
                string name = "joy" + to_string(event.jbutton.button);
                updatebutton(name, event.jbutton.down, 0, false);
                break;
            }

            case SDL_EVENT_GAMEPAD_ADDED:
                if (!controller) {
                    controller = SDL_OpenGamepad(event.gdevice.which);
                }
                break;
            case SDL_EVENT_GAMEPAD_REMOVED:
                if (controller &&
                    event.gdevice.which == SDL_GetJoystickID(SDL_GetGamepadJoystick(controller))) {
                    SDL_CloseGamepad(controller);
                    controller = find_controller();
                }
                break;
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            case SDL_EVENT_GAMEPAD_BUTTON_UP:
                if (controller &&
                    event.gdevice.which == SDL_GetJoystickID(SDL_GetGamepadJoystick(controller))) {
                    string name = "controller_";
                    auto sdl_name = SDL_GetGamepadStringForButton((SDL_GamepadButton)event.gbutton.button);
                    name += sdl_name ? sdl_name : cat(event.gbutton.button);
                    updatebutton(name, event.gbutton.down, 0, false);
                }
                break;
            case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
                const int deadzone = 8192;
                controller_axes[event.gaxis.axis] =
                    abs(event.gaxis.value) > deadzone ? event.gaxis.value / (float)0x8000 : 0;
                break;
            }

            case SDL_EVENT_WINDOW_RESIZED: {
                ScreenSizeChanged();
                // reload and bind shaders/textures here
                break;
            }
            case SDL_EVENT_WINDOW_MINIMIZED:
            case SDL_EVENT_WINDOW_HIDDEN:
                minimized = true;
                break;
            case SDL_EVENT_WINDOW_MAXIMIZED:
            case SDL_EVENT_WINDOW_RESTORED:
            case SDL_EVENT_WINDOW_SHOWN:
                minimized = false;
                break;
            case SDL_EVENT_WINDOW_EXPOSED:
                // This event seems buggy, it fires right after SDL_EVENT_WINDOW_MINIMIZED when the user minimizes?
                break;
            case SDL_EVENT_WINDOW_MOUSE_LEAVE:
                // never gets hit?
                /*
                for (int i = 1; i <= 5; i++)
                    updatemousebutton(i, false);
                */
                break;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                closebutton = true;
                break;

            case SDL_EVENT_DROP_FILE:
                dropped_file = event.drop.data;
                #if 0
                    SDL_free(event.drop.data);  // TODO(SDL3): not possible/needed?
                #endif
                break;

            case SDL_EVENT_TEXT_INPUT:
                textinput.text += event.text.text;
                break;

            case SDL_EVENT_TEXT_EDITING:
                textinput.editing = event.edit.text;
                textinput.cursor = event.edit.start;
                textinput.len = event.edit.length;
                break;
        }
    }

    // simulate mouse up events, since SDL won't send any if the mouse leaves the window while down
    // doesn't work
    /*
    for (int i = 1; i <= 5; i++)
        if (!(SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON(i)))
            updatemousebutton(i, false);
    */

    /*
    if (SDL_GetMouseFocus() != _sdl_window) {
        int A = 1;
    }
    */

    TextToSpeechUpdate();

    return closebutton || (noninteractivetestmode && frames >= noninteractivetestframes + 1);
}

void SDLWindowMinMax(int dir) {
    if (!_sdl_window) return;
    if (dir < 0) SDL_MinimizeWindow(_sdl_window);
    else if (dir > 0) SDL_MaximizeWindow(_sdl_window);
    else SDL_RestoreWindow(_sdl_window);
}

double SDLTime() { return lasttime; }
double SDLDeltaTime() { return frametime; }

// All this to avoid the allocation that operator[] forces.
KeyState &keymap_lookup(string_view name) {
    auto it = keymap.find(name);
    if (it == keymap.end()) {
        it = keymap.insert({ string(name), KeyState {} }).first;
    }
    return it->second;
}

pair<int64_t, int64_t> GetKS(string_view name) {
    auto &ks = keymap_lookup(name);
    #ifdef PLATFORM_TOUCH
        // delayed results by one frame, that way they get 1 frame over finger hovering over target,
        // which makes gl_hit work correctly
        // FIXME: this causes more lag on mobile, instead, set a flag that this is the first frame we're touching,
        // and make that into a special case inside gl_hit
        return ks.Prev();
    #else
        return ks.State();
    #endif
}

const char *GetUserKey(string_view_nt name) {
    if (!name.sv.starts_with(scancode_prefix)) {
        return name.c_str();
    }
    auto rest = name.sv.substr(scancode_prefix.size());
    auto it = scancode_lookup.find(rest);
    if (it == scancode_lookup.end()) {
        // This iterates thru an array and is slow, so we only do it once.
        auto sc = SDL_GetScancodeFromName(rest.data());
        auto kc = SDL_GetKeyFromScancode(sc, SDL_KMOD_NONE, false);
        auto kn = string(SDL_GetKeyName(kc));
        NameToLower(kn);
        it = scancode_lookup.insert({ string(rest), kn }).first;
    }
    return it->second.c_str();
}

bool KeyRepeat(string_view name) {
    auto &ks = keymap_lookup(name);
    return ks.repeat;
}

double GetKeyTime(string_view name, int on) {
    auto &ks = keymap_lookup(name);
    return ks.lasttime[on];
}

double2 GetKeyPos(string_view name, int on) {
    auto &ks = keymap_lookup(name);
    return ks.lastpos[on];
}

void SDLTitle(string_view_nt title) {
    LOBSTER_FRAME_PROFILE_THIS_SCOPE;
    SDL_SetWindowTitle(_sdl_window, title.c_str());
}

bool SDLWindowIcon(const uint8_t *rgba, const int2 &dim) {
    auto surf = SDL_CreateSurfaceFrom(dim.x, dim.y, SDL_PIXELFORMAT_RGBA32, (void *)rgba, dim.x * 4);
    if (!surf) return false;
    auto ok = SDL_SetWindowIcon(_sdl_window, surf);
    SDL_DestroySurface(surf);
    return ok;
}

int SDLWheelDelta() { return mousewheeldelta; }
bool SDLIsMinimized() { return minimized; }

bool SDLIsFocused() {
    if (!_sdl_window) return true;
    auto flags = SDL_GetWindowFlags(_sdl_window);
    return (flags & SDL_WINDOW_INPUT_FOCUS) && !(flags & SDL_WINDOW_OCCLUDED);
}

// A colour cursor from RGBA pixels, drawn by the OS. rgba2x (may be null) is the image for a 200% display: on macOS the
// NSCursor holds both, its size and hot spot in points.
void *SDLCursorFromImages(const uint8_t *rgba, const int2 &dim, const uint8_t *rgba2x, const int2 &dim2x, const int2 &hot) {
    if (!has_display) return nullptr;
    auto surf = SDL_CreateSurfaceFrom(dim.x, dim.y, SDL_PIXELFORMAT_RGBA32, (void *)rgba, dim.x * 4);
    if (!surf) return nullptr;
    if (rgba2x) {
        auto surf2x = SDL_CreateSurfaceFrom(dim2x.x, dim2x.y, SDL_PIXELFORMAT_RGBA32, (void *)rgba2x, dim2x.x * 4);
        if (surf2x) {
            SDL_AddSurfaceAlternateImage(surf, surf2x);  // (it keeps a reference)
            SDL_DestroySurface(surf2x);
        }
    }
    auto cursor = SDL_CreateColorCursor(surf, hot.x, hot.y);
    SDL_DestroySurface(surf);
    return cursor;
}

void SDLCursorDestroy(void *cursor) {
    if (has_display && cursor) SDL_DestroyCursor((SDL_Cursor *)cursor);
}

// Null: the system's own arrow.
bool SDLCursorSet(void *cursor) {
    if (!has_display) return false;
    return SDL_SetCursor(cursor ? (SDL_Cursor *)cursor : SDL_GetDefaultCursor());
}

// Shows or hides the cursor alone: unlike SDLCursor, no relative mode and no warp, so the mouse position goes on.
bool SDLCursorVisible(bool on) {
    if (!has_display) return false;
    return on ? SDL_ShowCursor() : SDL_HideCursor();
}

bool SDLCursor(bool on) {
    if (on == cursor) return cursor;
    cursor = !cursor;
    if (!has_display) {
        if (!cursor) clearfingers(false);
        return !cursor;
    }
    if (cursor) {
        if (fullscreen) SDL_SetWindowMouseGrab(_sdl_window, false);
        SDL_ShowCursor();
        SDL_SetWindowRelativeMouseMode(_sdl_window, false);
        SDL_WarpMouseInWindow(_sdl_window, float(cursorx), float(cursory));
    } else {
        // TODO(SDL3): Use float cursor position?
        float fcursorx, fcursory;
        SDL_GetMouseState(&fcursorx, &fcursory);
        cursorx = (int)fcursorx;
        cursory = (int)fcursory;
        if (fullscreen) SDL_SetWindowMouseGrab(_sdl_window, true);
        SDL_HideCursor();
        SDL_SetWindowRelativeMouseMode(_sdl_window, true);
        clearfingers(false);
    }
    return !cursor;
}

bool SDLGrab(bool on) {
    SDL_SetWindowMouseGrab(_sdl_window, on);
    return SDL_GetWindowMouseGrab(_sdl_window) == true;
}

void SDLMessageBox(string_view_nt title, string_view_nt msg) {
    if (!has_display) {
        LOG_ERROR(title, ": ", msg);
        return;
    }
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title.c_str(), msg.c_str(), _sdl_window);
}

bool SDLOpenURL(string_view url) {
    return SDL_OpenURL(url.data()) == 0;
}

int64_t SDLLoadFile(string_view_nt absfilename, string *dest, int64_t start, int64_t len) {
    LOG_DEBUG("SDLLoadFile: ", absfilename);
    auto f = SDL_IOFromFile(absfilename.c_str(), "rb");
    if (!f) return -1;
    auto filelen = SDL_SeekIO(f, 0, SDL_IO_SEEK_END);
    if (filelen < 0 || filelen == LLONG_MAX) {
        // If SDL_SeekIO fails it is supposed to return -1, but on Linux it returns LLONG_MAX instead.
        SDL_CloseIO(f);
        LOG_INFO("SDLLoadFile: ", absfilename, " failed to determine file size.");
        return -1;
    }
    if (!len) {  // Just the file length requested.
        SDL_CloseIO(f);
        return filelen;
    }
    if (len < 0) len = filelen;
    SDL_SeekIO(f, start, SDL_IO_SEEK_SET);
    dest->resize((size_t)len);
    auto rlen = SDL_ReadIO(f, &(*dest)[0], (size_t)len);
    SDL_CloseIO(f);
    if (len != (int64_t)rlen) {
        LOG_INFO("SDLLoadFile: ", absfilename, " file is not of requested length. requested: ", len, " found: ", rlen);
        return -1;
    }
    return  len;
}

bool ScreenShot(string_view_nt filename, int2 targetsize) {
    // We always read back at the full screen resolution: glReadPixels forces a GPU->CPU sync
    // regardless of the amount of data, so a GPU-side downscale (temp FBO + glBlitFramebuffer
    // before a smaller readback) wouldn't avoid that stall, and it comes with real drawbacks:
    // the default framebuffer can be multisampled, and glBlitFramebuffer with both scaling and
    // MSAA in a single blit is not permitted, so it would need a separate resolve pass, an FBO
    // allocation, and matching-format juggling every call. Screenshots are one-off events, so
    // the extra bytes read back at full res are cheap, and a high quality CPU resample via
    // stb_image_resize is simpler and more robust.
    auto pixels = ReadPixels(int2(0), screensize);
    auto size = screensize;
    if (targetsize != int2(0) && targetsize != screensize) {
        auto resized = new uint8_t[targetsize.x * targetsize.y * 3];
        // The framebuffer holds sRGB-encoded bytes, so resample in linear light (the _srgb
        // variant de-gammas, resizes, then re-gammas) to avoid darkening on downscale.
        stbir_resize_uint8_srgb(pixels, screensize.x, screensize.y, screensize.x * 3,
                                resized, targetsize.x, targetsize.y, targetsize.x * 3,
                                STBIR_RGB);
        delete[] pixels;
        pixels = resized;
        size = targetsize;
    }
    stbi_flip_vertically_on_write(0);
    auto ok = stbi_write_png(filename.c_str(), size.x, size.y, 3, pixels, size.x * 3);
    delete[] pixels;
    return ok != 0;
}

void SDLTestMode(int num_frames) {
    noninteractivetestmode = true;
    noninteractivetestframes = num_frames;
}
void SDLStartInBackground() { startinbackground = true; }

int SDLScreenDPI(int screen) {
    if (!has_display) return 96;
    // TODO(SDL3): "SDL_GetDisplayDPI() - not reliable across platforms,
    // approximately replaced by multiplying SDL_GetWindowDisplayScale() times
    // 160 on iPhone and Android, and 96 on other platforms."
    //
    // However, since we are given the screen here, we should use
    // SDL_GetDisplayContentScale(). This is not as good as using
    // SDL_GetWindowDisplayScale(), since that takes into account the window
    // scaling, which may be different than the display scale.
    float scale = SDL_GetDisplayContentScale(screen);
    if (scale == 0.f) {
        LOG_ERROR("SDL_GetDisplayContentScale: ", SDL_GetError());
        scale = 1.f;
    }
    #if SDL_PLATFORM_IOS || SDL_PLATFORM_ANDROID
        float scalar = 160.0;
    #else
        float scalar = 96.0;
    #endif
    return int(scale * scalar);
}

void SDLStartTextInput(int2 pos, int2 size) {
    SDL_StartTextInput(_sdl_window);
    SDL_Rect rect = { pos.x, pos.y, size.x, size.y };
    SDL_SetTextInputArea(_sdl_window, &rect, 0);  // TODO(SDL3): cursor parameter?
    textinput = TextInput();
}

TextInput &SDLTextInputState() {
    return textinput;
}

void SDLTextInputSet(string_view t) {
    textinput.text = t;
}

void SDLEndTextInput() {
    SDL_StopTextInput(_sdl_window);
}

const char *SDLControllerDataBase(const string& buf) {
    return SDL_AddGamepadMapping(buf.c_str()) >= 0 ? nullptr : SDL_GetError();
}

string SDLGetClipBoard() {
    auto s = SDL_GetClipboardText();
    string contents(s);
    SDL_free(s);
    return contents;
}

void SDLSetClipBoard(const char *contents) {
    SDL_SetClipboardText(contents);
}
