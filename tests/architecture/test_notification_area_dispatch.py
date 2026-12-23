# SPDX-License-Identifier: LGPL-2.1-or-later
"""Notification filtering and delivery must occur on the widget thread."""
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[2] / 'src/Gui/NotificationArea.cpp'
DISPATCH = SOURCE.parent / 'private/NotificationDispatch.h'


def test_notification_delivery_uses_context_queue_and_shutdown_fence():
    source = SOURCE.read_text()
    assert 'static void deliverNotificationLog(' in source
    delivery = source.split('static void deliverNotificationLog(', 1)[1].split(
        'void NotificationAreaObserver::sendLog(', 1)[0]
    observer = source.split('void NotificationAreaObserver::sendLog(', 1)[1].split(
        '/******************* Notification Widget', 1)[0]
    assert 'notificationArea->areDeveloperWarningsActive()' in delivery
    assert 'notificationArea->pushNotification(' in delivery
    assert 'Gui::Internal::dispatchNotification(' in observer
    assert 'deliverNotificationLog(area,' in observer
    dispatcher = DISPATCH.read_text()
    assert 'QThread::currentThread() == application->thread()' in dispatcher
    assert 'QMetaObject::invokeMethod(application,' in dispatcher
    assert 'Qt::QueuedConnection' in dispatcher
    assert 'accepting->load()' in dispatcher
    push = source.split('void NotificationArea::pushNotification(', 1)[1].split(
        'bool NotificationArea::confirmationRequired(', 1)[0]
    assert 'Gui::Internal::dispatchNotification' in push
    assert push.index('Gui::Internal::dispatchNotification') < push.index('confirmationRequired(level)')
    assert 'pushNotificationOnGui(notifiername, message, level)' in push
    assert push.index('showConfirmationDialog(notifiername, message)') < push.index('!accepting->load()')
    assert push.index('!accepting->load()') < push.index('pImp->requireConfirmationCriticalMessageDuringRestoring = false')
    assert 'pImp->inhibitTimer.start(' in push
    shutdown = source.split('NotificationArea::~NotificationArea()', 1)[1].split(
        'void NotificationArea::cleanupNotificationsPanel()', 1)[0]
    assert shutdown.index('accepting->store(false)') < shutdown.index('observer.reset()')
    assert shutdown.index('observer.reset()') < shutdown.index('cleanupNotificationsPanel()')
