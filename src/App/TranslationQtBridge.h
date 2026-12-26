// SPDX-License-Identifier: LGPL-2.1-or-later
// SPDX-FileNotice: Part of the FreeCAD project.

#ifndef APP_TRANSLATIONQTBRIDGE_H
#define APP_TRANSLATIONQTBRIDGE_H

#include <FCGlobal.h>

#include <functional>
#include <future>

class QObject;

namespace App
{

namespace TranslationQtBridgeDetail
{

AppExport std::future<bool> queueOnObject(QObject* receiver, std::function<bool()> operation);

}  // namespace TranslationQtBridgeDetail

void installTranslationQtBridge();

}  // namespace App

#endif  // APP_TRANSLATIONQTBRIDGE_H

