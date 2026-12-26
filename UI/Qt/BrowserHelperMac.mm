/*
 * Copyright (c) 2026, The Browser developers
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

// What the helper (BrowserHelper.cpp) does differently on macOS, where its windows cannot be part of the browser's.
// They are never shown. The browser shows the layer a page is drawn on in its own window, and sends the input.

#include <UI/Qt/BrowserHelperMac.h>
#include <UI/Qt/PageHost.h>

#include <QApplication>
#include <QCursor>
#include <QFocusEvent>
#include <QJsonArray>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPointingDevice>
#include <QWheelEvent>
#include <QWidget>

#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>

namespace Ladybird::BrowserHelperMac {

void before_application_starts()
{
    // No icon in the Dock and no menu bar: the user sees one program, the browser.
    qputenv("QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM", "1");
}

void application_started()
{
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
}

static Qt::KeyboardModifiers modifiers_from(int keys)
{
    // Qt calls Cmd "Control" here, and Ctrl "Meta".
    Qt::KeyboardModifiers modifiers;
    modifiers.setFlag(Qt::ShiftModifier, keys & 1);
    modifiers.setFlag(Qt::MetaModifier, keys & 2);
    modifiers.setFlag(Qt::AltModifier, keys & 4);
    modifiers.setFlag(Qt::ControlModifier, keys & 8);
    return modifiers;
}

static Qt::Key key_from(int code, QString const& plain)
{
    switch (code) {
    case kVK_Return:
        return Qt::Key_Return;
    case kVK_ANSI_KeypadEnter:
        return Qt::Key_Enter;
    case kVK_Tab:
        return Qt::Key_Tab;
    case kVK_Delete:
        return Qt::Key_Backspace;
    case kVK_ForwardDelete:
        return Qt::Key_Delete;
    case kVK_Escape:
        return Qt::Key_Escape;
    case kVK_Command:
    case kVK_RightCommand:
        return Qt::Key_Control;
    case kVK_Control:
    case kVK_RightControl:
        return Qt::Key_Meta;
    case kVK_Shift:
    case kVK_RightShift:
        return Qt::Key_Shift;
    case kVK_Option:
    case kVK_RightOption:
        return Qt::Key_Alt;
    case kVK_CapsLock:
        return Qt::Key_CapsLock;
    case kVK_ANSI_KeypadClear:
        return Qt::Key_Clear;
    case kVK_Home:
        return Qt::Key_Home;
    case kVK_End:
        return Qt::Key_End;
    case kVK_PageUp:
        return Qt::Key_PageUp;
    case kVK_PageDown:
        return Qt::Key_PageDown;
    case kVK_LeftArrow:
        return Qt::Key_Left;
    case kVK_RightArrow:
        return Qt::Key_Right;
    case kVK_UpArrow:
        return Qt::Key_Up;
    case kVK_DownArrow:
        return Qt::Key_Down;
    case kVK_Help:
        return Qt::Key_Insert;
    case kVK_F1:
        return Qt::Key_F1;
    case kVK_F2:
        return Qt::Key_F2;
    case kVK_F3:
        return Qt::Key_F3;
    case kVK_F4:
        return Qt::Key_F4;
    case kVK_F5:
        return Qt::Key_F5;
    case kVK_F6:
        return Qt::Key_F6;
    case kVK_F7:
        return Qt::Key_F7;
    case kVK_F8:
        return Qt::Key_F8;
    case kVK_F9:
        return Qt::Key_F9;
    case kVK_F10:
        return Qt::Key_F10;
    case kVK_F11:
        return Qt::Key_F11;
    case kVK_F12:
        return Qt::Key_F12;
    default:
        break;
    }
    if (plain.isEmpty())
        return Qt::Key_unknown;
    return static_cast<Qt::Key>(plain.at(0).toUpper().unicode());
}

void place(QWidget& window, QJsonObject const& at)
{
    auto scale = at.value("scale").toDouble(1);
    auto corner = at.value("at").toArray();
    QRect area(qRound(corner.at(0).toDouble()), qRound(corner.at(1).toDouble()),
        qRound(at.value("width").toDouble() / scale), qRound(at.value("height").toDouble() / scale));
    if (window.geometry() != area && area.isValid())
        window.setGeometry(area);
}

void input(WebContentView& view, QJsonValue const& input)
{
    // The buttons held, which every pointer event says.
    static Qt::MouseButtons s_held;
    if (input.toString() == "Leave") {
        QEvent event { QEvent::Leave };
        QCoreApplication::sendEvent(&view, &event);
        return;
    }
    auto object = input.toObject();
    if (object.isEmpty())
        return;
    auto kind = object.begin().key();
    if (kind == "Focus") {
        view.set_has_system_focus(object.begin().value().toBool());
        return;
    }
    auto of = object.begin().value().toObject();
    auto modifiers = modifiers_from(of.value("keys").toInt());
    QPointF position { of.value("x").toDouble(), of.value("y").toDouble() };
    auto on_screen = view.mapToGlobal(position);
    auto now = static_cast<quint64>(NSProcessInfo.processInfo.systemUptime * 1000);

    if (kind == "Motion") {
        QMouseEvent event { QEvent::MouseMove, position, position, on_screen, Qt::NoButton, s_held, modifiers };
        event.setTimestamp(now);
        QCoreApplication::sendEvent(&view, &event);
    } else if (kind == "Button") {
        static constexpr Qt::MouseButton buttons[] = { Qt::LeftButton, Qt::MiddleButton, Qt::RightButton, Qt::BackButton, Qt::ForwardButton };
        auto button = buttons[qBound(0, of.value("button").toInt(), 4)];
        auto pressed = of.value("pressed").toBool();
        // A menu of the page's that is open: the press ends it, as it was not on it.
        if (auto* menu = QApplication::activePopupWidget(); menu && pressed) {
            menu->close();
            return;
        }
        s_held.setFlag(button, pressed);
        auto type = !pressed ? QEvent::MouseButtonRelease : of.value("clicks").toInt() == 2 ? QEvent::MouseButtonDblClick : QEvent::MouseButtonPress;
        QMouseEvent event { type, position, position, on_screen, button, s_held, modifiers };
        event.setTimestamp(now);
        QCoreApplication::sendEvent(&view, &event);
    } else if (kind == "Wheel") {
        QPoint pixels { qRound(of.value("dx").toDouble()), qRound(of.value("dy").toDouble()) };
        QWheelEvent event { position, on_screen, pixels, pixels * 2, s_held, modifiers, Qt::NoScrollPhase, false };
        event.setTimestamp(now);
        QCoreApplication::sendEvent(&view, &event);
    } else if (kind == "Key") {
        auto text = of.value("text").toString();
        // AppKit gives keys that type nothing a character of their own.
        if (!text.isEmpty() && text.at(0).unicode() >= 0xf700 && text.at(0).unicode() <= 0xf8ff)
            text.clear();
        auto code = of.value("code").toInt();
        QKeyEvent event {
            of.value("pressed").toBool() ? QEvent::KeyPress : QEvent::KeyRelease,
            key_from(code, of.value("plain").toString()), modifiers, 0, static_cast<quint32>(code), 0, text, of.value("repeat").toBool()
        };
        event.setTimestamp(now);
        QCoreApplication::sendEvent(&view, &event);
    }
}

QString pointer_name(QCursor const& cursor)
{
    switch (cursor.shape()) {
    case Qt::BlankCursor:
        return "none";
    case Qt::PointingHandCursor:
        return "pointer";
    case Qt::IBeamCursor:
        return "text";
    case Qt::CrossCursor:
        return "crosshair";
    case Qt::WaitCursor:
        return "wait";
    case Qt::BusyCursor:
        return "progress";
    case Qt::ForbiddenCursor:
        return "not-allowed";
    case Qt::WhatsThisCursor:
        return "help";
    case Qt::SizeAllCursor:
        return "move";
    case Qt::OpenHandCursor:
        return "grab";
    case Qt::ClosedHandCursor:
        return "grabbing";
    case Qt::SizeHorCursor:
    case Qt::SplitHCursor:
        return "ew-resize";
    case Qt::SizeVerCursor:
    case Qt::SplitVCursor:
        return "ns-resize";
    case Qt::SizeBDiagCursor:
        return "nesw-resize";
    case Qt::SizeFDiagCursor:
        return "nwse-resize";
    case Qt::DragCopyCursor:
        return "copy";
    case Qt::DragLinkCursor:
        return "alias";
    default:
        return "default";
    }
}

}
