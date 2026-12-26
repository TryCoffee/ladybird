/*
 * Copyright (c) 2026, The Browser developers
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <UI/Qt/WebContentView.h>

#include <QJsonObject>
#include <QString>

class QCursor;
class QWidget;

namespace Ladybird::BrowserHelperMac {

void before_application_starts();
void application_started();

// "Place" and "Input" of engines/protocol.rs.
void place(QWidget& window, QJsonObject const&);
void input(WebContentView&, QJsonValue const&);

// As CSS calls it.
QString pointer_name(QCursor const&);

}
