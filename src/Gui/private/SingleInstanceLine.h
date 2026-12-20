// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <QIODevice>
#include <QString>

namespace Gui::Internal
{

// The caller checks canReadLine(), so read exactly one complete UTF-8 line.
inline QString readCompleteLine(QIODevice& device)
{
    QByteArray line = device.readLine();
    line.chop(1);  // newline
    if (line.endsWith('\r')) {
        line.chop(1);
    }
    return QString::fromUtf8(line);
}

}  // namespace Gui::Internal
