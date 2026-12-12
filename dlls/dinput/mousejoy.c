/*
 * DirectInput: the mouse as a game controller (MouseAsJoystick)
 *
 * Some games read a game controller's stick but ignore the mouse.  With
 * MouseAsJoystick set for such a game and no real game controller attached,
 * DirectInput offers one more game controller, "Mouse as joystick": sideways
 * mouse motion moves its X axis, so the game turns while the mouse moves, by
 * about the distance it moved.  The Y axis stays centred.  The left, right and
 * middle buttons are its buttons 1-3 and can also press keyboard keys
 * (MouseButtonKeys), for games that only know keys.
 *
 * Mouse input counts only while the game's window is the foreground window and
 * covers its monitor.  Then the device also confines the cursor to one point at
 * the window's centre and hides it, so the Mac driver reports every motion as a
 * relative delta; it lets go as soon as either stops being true, and on
 * Unacquire.  In an isolated run (CELLAR_ISOLATED=1) it never touches the
 * cursor; motion sent into Wine (SendInput) still turns the game.
 *
 * Settings, string values under HKCU\Software\Wine\DirectInput or
 * HKCU\Software\Wine\AppDefaults\<app.exe>\DirectInput:
 *   MouseAsJoystick   "y" offers the device (default: off).
 *   MouseSensitivity  turn speed scale, a decimal number (default 1.0).  At 1.0,
 *                     1000 mouse counts a second push the stick all the way;
 *                     faster motion is kept and turned a moment later.
 *   MouseButtonKeys   DirectInput key codes the left, right and middle buttons
 *                     also press, e.g. "0x21,0x13" (F, R); 0 for none.
 *
 * Copyright 2026 Cellar
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "windef.h"
#include "winbase.h"
#include "wingdi.h"
#include "winternl.h"
#include "winuser.h"
#include "winerror.h"
#include "winreg.h"
#include "dinput.h"
#include "hidusage.h"

#include "dinput_private.h"
#include "device_private.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(mousejoy);

/* {6d6f7573-656a-6f79-8000-63656c6c6172} */
const GUID GUID_MouseJoystick = {0x6d6f7573, 0x656a, 0x6f79, {0x80, 0x00, 0x63, 0x65, 0x6c, 0x6c, 0x61, 0x72}};

#define FULL_STICK_COUNTS_PER_SECOND 1000.0
#define SMOOTHING_SECONDS            0.025  /* each motion is spread over about this long */
#define MAX_BANK_SECONDS             0.6    /* at most this much full-stick turning is kept */

struct mousejoy_config
{
    BOOL enabled;
    double sensitivity;
    BYTE button_keys[3];
};

struct mousejoy
{
    struct dinput_device base;
    struct mousejoy_config config;
    BOOL isolated;

    double bank;               /* mouse counts not yet turned into stick movement */
    LARGE_INTEGER freq, last_poll;
    double stick;              /* X position, -1 .. 1 */
    BOOL engaged;              /* the game's window is foreground and fullscreen */
    BOOL capturing;            /* we confined and hid the cursor */
    RECT capture_rect;
    BOOL keys_down[3];

    LONG polls, motion_events; /* for tracing */
};

static const struct dinput_device_vtbl mousejoy_vtbl;

static inline struct mousejoy *impl_from_IDirectInputDevice8W( IDirectInputDevice8W *iface )
{
    return CONTAINING_RECORD( CONTAINING_RECORD( iface, struct dinput_device, IDirectInputDevice8W_iface ),
                              struct mousejoy, base );
}

BOOL is_mousejoy_device( struct dinput_device *device )
{
    return device->vtbl == &mousejoy_vtbl;
}

static void read_config( struct mousejoy_config *config )
{
    WCHAR buffer[64], *p, *end;
    HKEY hkey, appkey;
    double value;
    int i;

    memset( config, 0, sizeof(*config) );
    config->sensitivity = 1.0;

    get_app_key( &hkey, &appkey );
    if (!get_config_key( hkey, appkey, L"MouseAsJoystick", buffer, sizeof(buffer) ))
        config->enabled = (buffer[0] == 'y' || buffer[0] == 'Y' || buffer[0] == 't' || buffer[0] == 'T' ||
                           buffer[0] == '1');
    if (!get_config_key( hkey, appkey, L"MouseSensitivity", buffer, sizeof(buffer) ))
    {
        value = wcstod( buffer, &end );
        if (end != buffer && value > 0.0 && value <= 100.0) config->sensitivity = value;
    }
    if (!get_config_key( hkey, appkey, L"MouseButtonKeys", buffer, sizeof(buffer) ))
    {
        p = buffer;
        for (i = 0; i < ARRAY_SIZE(config->button_keys) && *p; i++)
        {
            config->button_keys[i] = wcstoul( p, &end, 0 ) & 0xff;
            if (end == p) break;
            p = end;
            while (*p == ',' || *p == ' ') p++;
        }
    }
    if (appkey) RegCloseKey( appkey );
    if (hkey) RegCloseKey( hkey );
}

static BOOL real_game_controller_present( DWORD version )
{
    DIDEVICEINSTANCEW instance = {.dwSize = sizeof(instance)};
    return hid_joystick_enum_device( 0, 0, &instance, version, 0 ) == DI_OK;
}

static void fill_instance( DIDEVICEINSTANCEW *instance, DWORD version )
{
    DWORD size = instance->dwSize;

    memset( instance, 0, size );
    instance->dwSize = size;
    instance->guidInstance = GUID_MouseJoystick;
    instance->guidProduct = GUID_MouseJoystick;
    if (version >= 0x0800)
        instance->dwDevType = DI8DEVTYPE_GAMEPAD | (DI8DEVTYPEGAMEPAD_STANDARD << 8) | DIDEVTYPE_HID;
    else
        instance->dwDevType = DIDEVTYPE_JOYSTICK | (DIDEVTYPEJOYSTICK_GAMEPAD << 8) | DIDEVTYPE_HID;
    lstrcpynW( instance->tszInstanceName, L"Mouse as joystick", MAX_PATH );
    lstrcpynW( instance->tszProductName, L"Mouse as joystick", MAX_PATH );
    if (size >= sizeof(DIDEVICEINSTANCEW))
    {
        instance->wUsagePage = HID_USAGE_PAGE_GENERIC;
        instance->wUsage = HID_USAGE_GENERIC_GAMEPAD;
    }
}

/* Offered only when the setting is on and no real game controller is attached. */
HRESULT mousejoy_enum_device( DWORD type, DWORD flags, DIDEVICEINSTANCEW *instance, DWORD version )
{
    struct mousejoy_config config;

    read_config( &config );
    if (!config.enabled) return DIERR_INPUTLOST;
    if (real_game_controller_present( version )) return DIERR_INPUTLOST;

    TRACE( "offering the mouse as a game controller\n" );
    fill_instance( instance, version );
    return DI_OK;
}

static BOOL try_enum_object( struct dinput_device *impl, const DIPROPHEADER *filter, DWORD flags,
                             enum_object_callback callback, UINT index, DIDEVICEOBJECTINSTANCEW *instance,
                             void *data )
{
    if (flags != DIDFT_ALL && !(flags & DIDFT_GETTYPE( instance->dwType ))) return DIENUM_CONTINUE;

    switch (filter->dwHow)
    {
    case DIPH_DEVICE:
        return callback( impl, index, NULL, instance, data );
    case DIPH_BYOFFSET:
        if (filter->dwObj != instance->dwOfs) return DIENUM_CONTINUE;
        return callback( impl, index, NULL, instance, data );
    case DIPH_BYID:
        if ((filter->dwObj & 0x00ffffff) != (instance->dwType & 0x00ffffff)) return DIENUM_CONTINUE;
        return callback( impl, index, NULL, instance, data );
    case DIPH_BYUSAGE:
        if (HIWORD( filter->dwObj ) != instance->wUsagePage) return DIENUM_CONTINUE;
        if (LOWORD( filter->dwObj ) != instance->wUsage) return DIENUM_CONTINUE;
        return callback( impl, index, NULL, instance, data );
    }

    return DIENUM_CONTINUE;
}

/* Object indexes: 0 X axis, 1 Y axis, 2..4 buttons. */
static HRESULT mousejoy_enum_objects( IDirectInputDevice8W *iface, const DIPROPHEADER *filter,
                                      DWORD flags, enum_object_callback callback, void *context )
{
    struct mousejoy *impl = impl_from_IDirectInputDevice8W( iface );
    DIDEVICEOBJECTINSTANCEW instances[] =
    {
        {
            .dwSize = sizeof(DIDEVICEOBJECTINSTANCEW),
            .guidType = GUID_XAxis,
            .dwOfs = DIJOFS_X,
            .dwType = DIDFT_ABSAXIS|DIDFT_MAKEINSTANCE(0),
            .dwFlags = DIDOI_ASPECTPOSITION,
            .tszName = L"X Axis",
            .wUsagePage = HID_USAGE_PAGE_GENERIC,
            .wUsage = HID_USAGE_GENERIC_X,
        },
        {
            .dwSize = sizeof(DIDEVICEOBJECTINSTANCEW),
            .guidType = GUID_YAxis,
            .dwOfs = DIJOFS_Y,
            .dwType = DIDFT_ABSAXIS|DIDFT_MAKEINSTANCE(1),
            .dwFlags = DIDOI_ASPECTPOSITION,
            .tszName = L"Y Axis",
            .wUsagePage = HID_USAGE_PAGE_GENERIC,
            .wUsage = HID_USAGE_GENERIC_Y,
        },
        {
            .dwSize = sizeof(DIDEVICEOBJECTINSTANCEW),
            .guidType = GUID_Button,
            .dwOfs = DIJOFS_BUTTON(0),
            .dwType = DIDFT_PSHBUTTON|DIDFT_MAKEINSTANCE(0),
            .tszName = L"Button 0",
            .wUsagePage = HID_USAGE_PAGE_BUTTON,
            .wUsage = 1,
        },
        {
            .dwSize = sizeof(DIDEVICEOBJECTINSTANCEW),
            .guidType = GUID_Button,
            .dwOfs = DIJOFS_BUTTON(1),
            .dwType = DIDFT_PSHBUTTON|DIDFT_MAKEINSTANCE(1),
            .tszName = L"Button 1",
            .wUsagePage = HID_USAGE_PAGE_BUTTON,
            .wUsage = 2,
        },
        {
            .dwSize = sizeof(DIDEVICEOBJECTINSTANCEW),
            .guidType = GUID_Button,
            .dwOfs = DIJOFS_BUTTON(2),
            .dwType = DIDFT_PSHBUTTON|DIDFT_MAKEINSTANCE(2),
            .tszName = L"Button 2",
            .wUsagePage = HID_USAGE_PAGE_BUTTON,
            .wUsage = 3,
        },
    };
    BOOL ret;
    DWORD i;

    for (i = 0; i < ARRAY_SIZE(instances); ++i)
    {
        ret = try_enum_object( &impl->base, filter, flags, callback, i, instances + i, context );
        if (ret != DIENUM_CONTINUE) return DIENUM_STOP;
    }

    return DIENUM_CONTINUE;
}

static LONG axis_value( struct mousejoy *impl, int index, double position )
{
    const struct object_properties *properties = impl->base.object_properties + index;
    LONG range_min = 0, range_max = 0xfffe;

    if (properties->range_min != DIPROPRANGE_NOMIN) range_min = properties->range_min;
    if (properties->range_max != DIPROPRANGE_NOMAX) range_max = properties->range_max;
    if (position < -1.0) position = -1.0;
    if (position > 1.0) position = 1.0;
    return (LONG)round( range_min + (position + 1.0) / 2.0 * (range_max - range_min) );
}

static void set_axes( struct mousejoy *impl )
{
    LONG *state = (LONG *)impl->base.device_state;
    state[DIJOFS_X / sizeof(LONG)] = axis_value( impl, 0, impl->stick );
    state[DIJOFS_Y / sizeof(LONG)] = axis_value( impl, 1, 0.0 );
}

/* The game's window is the foreground window and covers its whole monitor. */
static BOOL game_is_active_fullscreen( HWND *window )
{
    MONITORINFO info = {.cbSize = sizeof(info)};
    HWND foreground = GetForegroundWindow();
    HMONITOR monitor;
    DWORD pid;
    RECT rect;

    if (!foreground || !GetWindowThreadProcessId( foreground, &pid ) || pid != GetCurrentProcessId())
        return FALSE;
    if (!IsWindowVisible( foreground ) || IsIconic( foreground )) return FALSE;
    if (!GetWindowRect( foreground, &rect )) return FALSE;
    if (!(monitor = MonitorFromWindow( foreground, MONITOR_DEFAULTTONULL ))) return FALSE;
    if (!GetMonitorInfoW( monitor, &info )) return FALSE;
    *window = foreground;
    return rect.left <= info.rcMonitor.left && rect.top <= info.rcMonitor.top &&
           rect.right >= info.rcMonitor.right && rect.bottom >= info.rcMonitor.bottom;
}

static void release_capture( struct mousejoy *impl )
{
    if (!impl->capturing) return;
    TRACE( "releasing the cursor\n" );
    ClipCursor( NULL );
    ShowCursor( TRUE );
    impl->capturing = FALSE;
}

/* Called with the device's lock held, on the game's thread (Acquire, Poll). */
static void update_engagement( struct mousejoy *impl )
{
    HWND window = NULL;
    BOOL engaged = game_is_active_fullscreen( &window );
    RECT clip, rect;

    if (engaged != impl->engaged)
    {
        TRACE( "%s\n", engaged ? "engaged: the game is active and fullscreen" : "disengaged" );
        impl->engaged = engaged;
        impl->bank = 0.0;
        impl->stick = 0.0;
    }

    if (!engaged || impl->isolated)
    {
        release_capture( impl );
        return;
    }

    /* Confine the cursor to one point at the window's centre: the Mac driver then
     * sends every motion as a relative delta.  Re-assert it when someone else
     * (the driver, when the user switches apps) cleared it. */
    if (!GetWindowRect( window, &rect )) return;
    impl->capture_rect.left = (rect.left + rect.right) / 2;
    impl->capture_rect.top = (rect.top + rect.bottom) / 2;
    impl->capture_rect.right = impl->capture_rect.left + 1;
    impl->capture_rect.bottom = impl->capture_rect.top + 1;

    if (!impl->capturing)
    {
        TRACE( "capturing the cursor at %s\n", wine_dbgstr_rect( &impl->capture_rect ) );
        ShowCursor( FALSE );
        impl->capturing = TRUE;
        ClipCursor( &impl->capture_rect );
    }
    else if (GetClipCursor( &clip ) && !EqualRect( &clip, &impl->capture_rect ))
        ClipCursor( &impl->capture_rect );
}

static HRESULT mousejoy_poll( IDirectInputDevice8W *iface )
{
    struct mousejoy *impl = impl_from_IDirectInputDevice8W( iface );
    double dt, gain, take, rate, max_bank;
    LARGE_INTEGER now;

    check_dinput_events();

    EnterCriticalSection( &impl->base.crit );
    update_engagement( impl );

    QueryPerformanceCounter( &now );
    dt = (double)(now.QuadPart - impl->last_poll.QuadPart) / impl->freq.QuadPart;
    /* A game may Poll and then GetDeviceState, which polls again: keep the value. */
    if (dt >= 0.002)
    {
        impl->last_poll = now;
        if (dt > 0.1) dt = 0.1;

        gain = impl->config.sensitivity / FULL_STICK_COUNTS_PER_SECOND; /* stick per count/s */
        take = impl->bank * min( 1.0, dt / SMOOTHING_SECONDS );
        rate = take / dt * gain;
        if (rate > 1.0) { rate = 1.0; take = dt / gain; }
        else if (rate < -1.0) { rate = -1.0; take = -dt / gain; }
        impl->bank -= take;

        max_bank = MAX_BANK_SECONDS / gain;
        if (impl->bank > max_bank) impl->bank = max_bank;
        if (impl->bank < -max_bank) impl->bank = -max_bank;
        if (fabs( impl->bank ) < 0.05) impl->bank = 0.0;

        impl->stick = rate;
        set_axes( impl );

        impl->polls++;
        if (rate != 0.0 || impl->polls % 512 == 0)
            TRACE( "poll %ld dt %.1f ms stick %+.3f bank %+.1f x %ld (range %ld..%ld)\n", impl->polls, dt * 1000.0,
                   rate, impl->bank, ((LONG *)impl->base.device_state)[0], impl->base.object_properties[0].range_min,
                   impl->base.object_properties[0].range_max );
    }
    LeaveCriticalSection( &impl->base.crit );

    return DI_OK;
}

/* On the input thread, for every raw mouse event.  Fills keys_down and keys_up
 * with the DirectInput key codes to press and release, 0 for none. */
void dinput_mousejoy_rawinput_hook( IDirectInputDevice8W *iface, RAWINPUT *ri, BYTE keys_down[3], BYTE keys_up[3] )
{
    static const USHORT down_flags[3] = {RI_MOUSE_BUTTON_1_DOWN, RI_MOUSE_BUTTON_2_DOWN, RI_MOUSE_BUTTON_3_DOWN};
    static const USHORT up_flags[3] = {RI_MOUSE_BUTTON_1_UP, RI_MOUSE_BUTTON_2_UP, RI_MOUSE_BUTTON_3_UP};
    struct mousejoy *impl = impl_from_IDirectInputDevice8W( iface );
    USHORT buttons = ri->data.mouse.usButtonFlags;
    BOOL notify = FALSE;
    BYTE value;
    DWORD seq;
    int i;

    memset( keys_down, 0, 3 );
    memset( keys_up, 0, 3 );

    EnterCriticalSection( &impl->base.crit );
    seq = impl->base.dinput->evsequence++;

    /* Motion counts only while the game is active and fullscreen; an absolute
     * move (a warp, the cursor coming back) is no motion. */
    if (impl->engaged && !(ri->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) && ri->data.mouse.lLastX)
    {
        impl->bank += ri->data.mouse.lLastX;
        impl->motion_events++;
        notify = TRUE;
    }

    for (i = 0; i < 3; i++)
    {
        if (buttons & down_flags[i]) value = 0x80;
        else if (buttons & up_flags[i]) value = 0;
        else continue;
        if (value && !impl->engaged) continue;
        if (impl->base.device_state[DIJOFS_BUTTON(i)] == value) continue;

        impl->base.device_state[DIJOFS_BUTTON(i)] = value;
        queue_event( iface, 2 + i, value, GetCurrentTime(), seq );
        notify = TRUE;
        TRACE( "button %d %s\n", i + 1, value ? "down" : "up" );

        if (!impl->config.button_keys[i]) continue;
        if (value && !impl->keys_down[i]) keys_down[i] = impl->config.button_keys[i];
        else if (!value && impl->keys_down[i]) keys_up[i] = impl->config.button_keys[i];
        impl->keys_down[i] = !!value;
    }

    if (notify && impl->base.hEvent) SetEvent( impl->base.hEvent );
    LeaveCriticalSection( &impl->base.crit );
}

static HRESULT mousejoy_acquire( IDirectInputDevice8W *iface )
{
    struct mousejoy *impl = impl_from_IDirectInputDevice8W( iface );

    QueryPerformanceCounter( &impl->last_poll );
    impl->bank = 0.0;
    impl->stick = 0.0;
    impl->engaged = FALSE;
    memset( impl->base.device_state + DIJOFS_BUTTON(0), 0, 3 );
    memset( impl->keys_down, 0, sizeof(impl->keys_down) );
    set_axes( impl );
    update_engagement( impl );
    return DI_OK;
}

static HRESULT mousejoy_unacquire( IDirectInputDevice8W *iface )
{
    struct mousejoy *impl = impl_from_IDirectInputDevice8W( iface );

    release_capture( impl );
    impl->engaged = FALSE;
    TRACE( "unacquired after %ld polls, %ld motion events\n", impl->polls, impl->motion_events );
    return DI_OK;
}

static HRESULT mousejoy_get_property( IDirectInputDevice8W *iface, DWORD property,
                                      DIPROPHEADER *header, const DIDEVICEOBJECTINSTANCEW *instance )
{
    switch (property)
    {
    case (DWORD_PTR)DIPROP_PRODUCTNAME:
    case (DWORD_PTR)DIPROP_INSTANCENAME:
    {
        DIPROPSTRING *value = (DIPROPSTRING *)header;
        lstrcpynW( value->wsz, L"Mouse as joystick", ARRAY_SIZE(value->wsz) );
        return DI_OK;
    }
    case (DWORD_PTR)DIPROP_JOYSTICKID:
    {
        DIPROPDWORD *value = (DIPROPDWORD *)header;
        value->dwData = 0;
        return DI_OK;
    }
    }
    return DIERR_UNSUPPORTED;
}

static void mousejoy_destroy( IDirectInputDevice8W *iface )
{
    release_capture( impl_from_IDirectInputDevice8W( iface ) );
}

HRESULT mousejoy_create_device( struct dinput *dinput, const GUID *guid, IDirectInputDevice8W **out )
{
    struct mousejoy_config config;
    struct mousejoy *impl;
    const char *isolated;
    HRESULT hr;

    TRACE( "dinput %p, guid %s, out %p\n", dinput, debugstr_guid( guid ), out );

    *out = NULL;
    if (!IsEqualGUID( &GUID_MouseJoystick, guid )) return DIERR_DEVICENOTREG;
    read_config( &config );
    if (!config.enabled) return DIERR_DEVICENOTREG;

    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    dinput_device_init( &impl->base, &mousejoy_vtbl, guid, dinput );
    impl->base.crit.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": struct mousejoy*->base.crit");
    impl->config = config;
    isolated = getenv( "CELLAR_ISOLATED" );
    impl->isolated = isolated && *isolated && *isolated != '0';
    QueryPerformanceFrequency( &impl->freq );

    fill_instance( &impl->base.instance, dinput->dwVersion );
    impl->base.caps.dwDevType = impl->base.instance.dwDevType;
    impl->base.caps.dwFirmwareRevision = 100;
    impl->base.caps.dwHardwareRevision = 100;
    impl->base.dwCoopLevel = DISCL_NONEXCLUSIVE | DISCL_BACKGROUND;
    impl->base.use_raw_input = TRUE;

    if (FAILED(hr = dinput_device_init_device_format( &impl->base.IDirectInputDevice8W_iface ))) goto failed;
    set_axes( impl );

    TRACE( "created: sensitivity %.2f, button keys %#x %#x %#x, isolated %d\n", config.sensitivity,
           config.button_keys[0], config.button_keys[1], config.button_keys[2], impl->isolated );

    *out = &impl->base.IDirectInputDevice8W_iface;
    return DI_OK;

failed:
    IDirectInputDevice_Release( &impl->base.IDirectInputDevice8W_iface );
    return hr;
}

static const struct dinput_device_vtbl mousejoy_vtbl =
{
    mousejoy_destroy,
    mousejoy_poll,
    NULL,
    mousejoy_acquire,
    mousejoy_unacquire,
    mousejoy_enum_objects,
    mousejoy_get_property,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
};
