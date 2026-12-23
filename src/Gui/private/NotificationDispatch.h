// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <utility>

#include <QCoreApplication>
#include <QMetaObject>
#include <QThread>

namespace Gui::Internal
{
inline void dispatchNotification(
    std::shared_ptr<std::atomic_bool> accepting,
    std::function<void()> delivery
)
{
    auto* application = QCoreApplication::instance();
    if (!application) {
        return;
    }
    auto deliver = [accepting = std::move(accepting), delivery = std::move(delivery)] {
        if (accepting->load()) {
            delivery();
        }
    };
    if (QThread::currentThread() == application->thread()) {
        deliver();
    }
    else {
        QMetaObject::invokeMethod(application, std::move(deliver), Qt::QueuedConnection);
    }
}
}  // namespace Gui::Internal
