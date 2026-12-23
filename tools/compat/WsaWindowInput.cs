// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Media;

internal sealed class WsaWindowInput
{
    private const int MouseContact = WsaInputChannel.Contacts - 1;
    private const int Escape = 1;
    private readonly Window window;
    private readonly FrameworkElement surface;
    private readonly ToggleButton capture;
    private readonly WsaInputChannel connection;
    private readonly int width, height;
    private readonly Dictionary<int, int> touchSlots = new Dictionary<int, int>();
    private readonly HashSet<int> keys = new HashSet<int>();
    private readonly HashSet<int> buttons = new HashSet<int>();
    private int tracking, observedGeneration, wheelRemainder;
    private bool directClick, captured;

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern uint MapVirtualKey(uint code, uint mapType);

    [DllImport("user32.dll")]
    private static extern bool SetCursorPos(int x, int y);

    internal WsaWindowInput(Window window, FrameworkElement surface, ToggleButton capture,
                            WsaInputChannel connection, int width, int height)
    {
        this.window = window;
        this.surface = surface;
        this.capture = capture;
        this.connection = connection;
        this.width = width;
        this.height = height;
        surface.Focusable = true;
        surface.PreviewMouseDown += MouseDown;
        surface.PreviewMouseMove += MouseMove;
        surface.PreviewMouseUp += MouseUp;
        surface.PreviewMouseWheel += MouseWheel;
        surface.LostMouseCapture += (sender, e) => {
            ReleaseMouseButtons();
            if (captured)
                StopCapture();
        };
        surface.PreviewKeyDown += KeyChanged;
        surface.PreviewKeyUp += KeyChanged;
        surface.PreviewTouchDown += TouchDown;
        surface.PreviewTouchMove += TouchMove;
        surface.PreviewTouchUp += TouchUp;
        surface.LostTouchCapture += (sender, e) => EndTouch(e.TouchDevice.Id);
        window.Deactivated += (sender, e) => ReleaseControls();
        surface.LostKeyboardFocus += (sender, e) => ReleaseKeys();
        capture.Checked += (sender, e) => {
            if (!connection.Ready) {
                capture.IsChecked = false;
                return;
            }
            surface.Focus();
            captured = Mouse.Capture(surface);
            if (!captured) {
                capture.IsChecked = false;
                return;
            }
            surface.Cursor = Cursors.None;
            MoveWindowsPointerToCenter();
        };
        capture.Unchecked += (sender, e) => StopCapture();
    }

    internal void Refresh()
    {
        if (observedGeneration == connection.Generation && connection.Ready)
            return;
        observedGeneration = connection.Generation;
        directClick = false;
        wheelRemainder = 0;
        keys.Clear();
        buttons.Clear();
        touchSlots.Clear();
        if (captured)
            StopCapture();
        if (Mouse.Captured == surface)
            Mouse.Capture(null);
    }

    internal void AndroidKey(int code)
    {
        connection.Send(WsaInputChannel.Keyboard, WsaInputChannel.Key, code, 1, 0, 0, 0, WsaInputChannel.Key, code, 0);
    }

    private static int LinuxKey(System.Windows.Input.Key key)
    {
        switch (key) {
            case System.Windows.Input.Key.LeftShift: return 42;
            case System.Windows.Input.Key.RightShift: return 54;
            case System.Windows.Input.Key.LeftCtrl: return 29;
            case System.Windows.Input.Key.RightCtrl: return 97;
            case System.Windows.Input.Key.LeftAlt: return 56;
            case System.Windows.Input.Key.RightAlt: return 100;
            case System.Windows.Input.Key.Left: return 105;
            case System.Windows.Input.Key.Right: return 106;
            case System.Windows.Input.Key.Up: return 103;
            case System.Windows.Input.Key.Down: return 108;
            case System.Windows.Input.Key.Home: return 102;
            case System.Windows.Input.Key.End: return 107;
            case System.Windows.Input.Key.PageUp: return 104;
            case System.Windows.Input.Key.PageDown: return 109;
            case System.Windows.Input.Key.Insert: return 110;
            case System.Windows.Input.Key.Delete: return 111;
            case System.Windows.Input.Key.Divide: return 98;
            case System.Windows.Input.Key.Apps: return 139;
        }
        uint scan = MapVirtualKey((uint)KeyInterop.VirtualKeyFromKey(key), 4);
        return (scan >= 1 && scan <= 83) || scan == 86 || scan == 87 || scan == 88 ? (int)scan : 0;
    }

    private void KeyChanged(object sender, KeyEventArgs e)
    {
        var key = e.Key == System.Windows.Input.Key.System ? e.SystemKey : e.Key;
        int code = LinuxKey(key);
        if (code == 0 || !connection.Ready)
            return;
        if (captured && code == Escape && e.IsDown) {
            StopCapture();
        } else if (e.IsDown) {
            bool seen = keys.Contains(code);
            if ((!seen || e.IsRepeat) && connection.Send(WsaInputChannel.Keyboard, WsaInputChannel.Key, code, seen ? 2 : 1))
                keys.Add(code);
        } else if (keys.Remove(code)) {
            connection.Send(WsaInputChannel.Keyboard, WsaInputChannel.Key, code, 0);
        }
        e.Handled = true;
    }

    private void ReleaseKeys()
    {
        foreach (int code in keys)
            connection.Send(WsaInputChannel.Keyboard, WsaInputChannel.Key, code, 0);
        keys.Clear();
    }

    private Rect GuestArea()
    {
        double scale = Math.Min(surface.ActualWidth / width, surface.ActualHeight / height);
        double drawnWidth = width * scale, drawnHeight = height * scale;
        return new Rect((surface.ActualWidth - drawnWidth) / 2, (surface.ActualHeight - drawnHeight) / 2,
                        drawnWidth, drawnHeight);
    }

    private bool Position(Point point, bool clamp, out int x, out int y)
    {
        Rect area = GuestArea();
        x = y = 0;
        if (area.Width <= 0 || area.Height <= 0 || (!clamp && !area.Contains(point)))
            return false;
        x = Math.Max(0, Math.Min(width - 1, (int)((point.X - area.X) * width / area.Width)));
        y = Math.Max(0, Math.Min(height - 1, (int)((point.Y - area.Y) * height / area.Height)));
        return true;
    }

    private int NextTrackingId()
    {
        tracking = tracking % 65535 + 1;
        return tracking;
    }

    private bool StartContact(int slot, int x, int y)
    {
        return connection.Send(WsaInputChannel.Touchscreen,
            WsaInputChannel.Absolute, WsaInputChannel.Slot, slot,
            WsaInputChannel.Absolute, WsaInputChannel.TrackingId, NextTrackingId(),
            WsaInputChannel.Absolute, WsaInputChannel.PositionX, x,
            WsaInputChannel.Absolute, WsaInputChannel.PositionY, y,
            WsaInputChannel.Key, WsaInputChannel.TouchButton, 1);
    }

    private void MoveContact(int slot, int x, int y)
    {
        connection.Send(WsaInputChannel.Touchscreen,
            WsaInputChannel.Absolute, WsaInputChannel.Slot, slot,
            WsaInputChannel.Absolute, WsaInputChannel.PositionX, x,
            WsaInputChannel.Absolute, WsaInputChannel.PositionY, y);
    }

    private void ReleaseContact(int slot)
    {
        connection.Send(WsaInputChannel.Touchscreen,
            WsaInputChannel.Absolute, WsaInputChannel.Slot, slot,
            WsaInputChannel.Absolute, WsaInputChannel.TrackingId, -1,
            WsaInputChannel.Key, WsaInputChannel.TouchButton, touchSlots.Count > 0 || directClick ? 1 : 0);
    }

    private void TouchDown(object sender, TouchEventArgs e)
    {
        int x, y;
        if (!connection.Ready || captured || touchSlots.ContainsKey(e.TouchDevice.Id) ||
            !Position(e.GetTouchPoint(surface).Position, false, out x, out y))
            return;
        for (int slot = 0; slot < MouseContact; ++slot) {
            if (touchSlots.ContainsValue(slot))
                continue;
            if (StartContact(slot, x, y)) {
                touchSlots.Add(e.TouchDevice.Id, slot);
                if (!e.TouchDevice.Capture(surface))
                    EndTouch(e.TouchDevice.Id);
                surface.Focus();
                e.Handled = true;
            }
            return;
        }
    }

    private void TouchMove(object sender, TouchEventArgs e)
    {
        int slot, x, y;
        if (touchSlots.TryGetValue(e.TouchDevice.Id, out slot) &&
            Position(e.GetTouchPoint(surface).Position, true, out x, out y)) {
            MoveContact(slot, x, y);
            e.Handled = true;
        }
    }

    private void TouchUp(object sender, TouchEventArgs e)
    {
        if (EndTouch(e.TouchDevice.Id)) {
            e.TouchDevice.Capture(null);
            e.Handled = true;
        }
    }

    private bool EndTouch(int id)
    {
        int slot;
        if (!touchSlots.TryGetValue(id, out slot))
            return false;
        touchSlots.Remove(id);
        ReleaseContact(slot);
        return true;
    }

    private static int MouseCode(MouseButton button)
    {
        switch (button) {
            case MouseButton.Left: return 272;
            case MouseButton.Right: return 273;
            case MouseButton.Middle: return 274;
            case MouseButton.XButton1: return 275;
            case MouseButton.XButton2: return 276;
            default: return 0;
        }
    }

    private void MouseDown(object sender, MouseButtonEventArgs e)
    {
        if (e.StylusDevice != null || !connection.Ready)
            return;
        surface.Focus();
        if (captured) {
            int code = MouseCode(e.ChangedButton);
            if (code != 0 && connection.Send(WsaInputChannel.Mouse, WsaInputChannel.Key, code, 1))
                buttons.Add(code);
        } else if (e.ChangedButton == MouseButton.Left) {
            int x, y;
            if (!Position(e.GetPosition(surface), false, out x, out y) || !StartContact(MouseContact, x, y))
                return;
            directClick = true;
            if (!Mouse.Capture(surface))
                ReleaseMouseButtons();
        } else if (e.ChangedButton == MouseButton.Right) {
            AndroidKey(158);
        }
        e.Handled = true;
    }

    private Point ScreenCenter()
    {
        var area = GuestArea();
        var center = surface.PointToScreen(new Point(area.X + area.Width / 2, area.Y + area.Height / 2));
        return new Point(Math.Round(center.X), Math.Round(center.Y));
    }

    private void MoveWindowsPointerToCenter()
    {
        var center = ScreenCenter();
        SetCursorPos((int)center.X, (int)center.Y);
    }

    private void MouseMove(object sender, MouseEventArgs e)
    {
        if (e.StylusDevice != null || !connection.Ready)
            return;
        if (captured) {
            var position = surface.PointToScreen(e.GetPosition(surface));
            Point center = ScreenCenter();
            int dx = (int)Math.Round(position.X - center.X);
            int dy = (int)Math.Round(position.Y - center.Y);
            if (dx != 0 || dy != 0) {
                connection.Send(WsaInputChannel.Mouse, WsaInputChannel.Relative, 0, dx,
                                WsaInputChannel.Relative, 1, dy);
                SetCursorPos((int)center.X, (int)center.Y);
            }
        } else if (directClick) {
            int x, y;
            if (Position(e.GetPosition(surface), true, out x, out y))
                MoveContact(MouseContact, x, y);
        }
    }

    private void MouseUp(object sender, MouseButtonEventArgs e)
    {
        if (e.StylusDevice != null)
            return;
        if (captured) {
            int code = MouseCode(e.ChangedButton);
            if (buttons.Remove(code))
                connection.Send(WsaInputChannel.Mouse, WsaInputChannel.Key, code, 0);
        } else if (directClick && e.ChangedButton == MouseButton.Left) {
            directClick = false;
            ReleaseContact(MouseContact);
            Mouse.Capture(null);
        } else {
            return;
        }
        e.Handled = true;
    }

    private void MouseWheel(object sender, MouseWheelEventArgs e)
    {
        if (e.StylusDevice != null || !connection.Ready)
            return;
        wheelRemainder += e.Delta;
        int steps = wheelRemainder / 120;
        if (steps != 0) {
            wheelRemainder -= steps * 120;
            connection.Send(WsaInputChannel.Mouse, WsaInputChannel.Relative, 8, steps);
        }
        e.Handled = true;
    }

    private void ReleaseMouseButtons()
    {
        if (directClick) {
            directClick = false;
            ReleaseContact(MouseContact);
        }
        foreach (int code in buttons)
            connection.Send(WsaInputChannel.Mouse, WsaInputChannel.Key, code, 0);
        buttons.Clear();
    }

    private void StopCapture()
    {
        if (!captured)
            return;
        captured = false;
        ReleaseMouseButtons();
        surface.Cursor = null;
        if (Mouse.Captured == surface)
            Mouse.Capture(null);
        capture.IsChecked = false;
    }

    internal void ReleaseControls()
    {
        ReleaseKeys();
        ReleaseMouseButtons();
        foreach (int id in new List<int>(touchSlots.Keys))
            EndTouch(id);
        StopCapture();
        if (Mouse.Captured == surface)
            Mouse.Capture(null);
    }
}
