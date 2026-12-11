using System;
using System.Runtime.InteropServices;
using Avalonia.Controls;

namespace IsleCompanion.App.Services;

/// <summary>
/// [Overlays] Makes an overlay window click-through (mouse input falls to the game underneath), or interactive again.
/// This only changes the overlay window's OWN extended style flags - the standard Win32 recipe for HUD-style windows.
/// It never touches another process: nothing here injects into, hooks, or reads the game.
/// </summary>
internal static class WindowClickThrough
{
    private const int GWL_EXSTYLE = -20;
    private const long WS_EX_TRANSPARENT = 0x00000020L;   // mouse events pass through to whatever is behind
    private const long WS_EX_TOOLWINDOW  = 0x00000080L;   // no taskbar button / Alt-Tab entry
    private const long WS_EX_LAYERED     = 0x00080000L;   // required for WS_EX_TRANSPARENT to pass input to OTHER windows
    private const long WS_EX_NOACTIVATE  = 0x08000000L;   // clicking/dragging the overlay never steals focus from the game

    [DllImport("user32.dll", EntryPoint = "GetWindowLongPtrW", SetLastError = true)]
    private static extern IntPtr GetWindowLongPtr64(IntPtr hWnd, int nIndex);
    [DllImport("user32.dll", EntryPoint = "SetWindowLongPtrW", SetLastError = true)]
    private static extern IntPtr SetWindowLongPtr64(IntPtr hWnd, int nIndex, IntPtr value);
    [DllImport("user32.dll", EntryPoint = "GetWindowLongW", SetLastError = true)]
    private static extern int GetWindowLong32(IntPtr hWnd, int nIndex);
    [DllImport("user32.dll", EntryPoint = "SetWindowLongW", SetLastError = true)]
    private static extern int SetWindowLong32(IntPtr hWnd, int nIndex, int value);

    /// <summary>Applies the flags to an already-opened window. Returns false when there is nothing to apply them to (not Windows, no handle yet).</summary>
    public static bool Apply(Window window, bool clickThrough)
    {
        if (!OperatingSystem.IsWindows()) return false;
        try
        {
            var hwnd = window.TryGetPlatformHandle()?.Handle ?? IntPtr.Zero;
            if (hwnd == IntPtr.Zero) return false;

            long style = IntPtr.Size == 8
                ? GetWindowLongPtr64(hwnd, GWL_EXSTYLE).ToInt64()
                : GetWindowLong32(hwnd, GWL_EXSTYLE);

            style |= WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
            if (clickThrough) style |= WS_EX_TRANSPARENT; else style &= ~WS_EX_TRANSPARENT;

            if (IntPtr.Size == 8) SetWindowLongPtr64(hwnd, GWL_EXSTYLE, new IntPtr(style));
            else SetWindowLong32(hwnd, GWL_EXSTYLE, (int)style);
            return true;
        }
        catch (Exception ex)
        {
            AppLogger.Warn("[Overlays] Couldn't apply click-through style", ex);
            return false;
        }
    }
}
