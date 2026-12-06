// SPDX-License-Identifier: LGPL-2.1-or-later

#include "TranslationQtBridge.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QThread>
#include <QTranslator>

#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include <App/MainThreadSignal.h>
#include <Base/Interpreter.h>
#include <Base/ServiceProvider.h>
#include <Base/Translation.h>

namespace
{

struct InstalledTranslator
{
    std::unique_ptr<QTranslator> translator;
};

std::mutex translatorsMutex;
std::unordered_map<std::string, std::vector<InstalledTranslator>> translatorsByFile;

bool installTranslatorImpl(const std::string& filename);
bool removeTranslatorsImpl(const std::vector<std::string>& filenames);

class QtTranslator final : public Base::Translation::Translator
{
public:
    std::string translate(
        std::string_view context,
        std::string_view sourceText,
        std::string_view disambiguation,
        int n
    ) const override
    {
        const std::string contextString(context);
        const std::string sourceTextString(sourceText);
        const std::string disambiguationString(disambiguation);

        const QString translated = QCoreApplication::translate(
            contextString.c_str(),
            sourceTextString.c_str(),
            disambiguation.empty() ? nullptr : disambiguationString.c_str(),
            n
        );

        const QByteArray translatedUtf8 = translated.toUtf8();
        return std::string(translatedUtf8.constData(), translatedUtf8.size());
    }

    bool installTranslator(std::string_view filename) const override
    {
        const std::string file(filename);
        QCoreApplication* app = QCoreApplication::instance();
        if (!app || QThread::currentThread() == app->thread()) {
            return installTranslatorImpl(file);
        }

        // Same guard as MainThreadSignal::emitImpl: drop the GIL before waiting
        // on the GUI thread, or that thread cannot take it.
        std::optional<Base::PyGILStateRelease> release;
        if (Py_IsInitialized() && PyGILState_Check()) {
            release.emplace();
        }

        if (App::MainThreadSignalConfig::hasHooks()) {
            // Through the GUI marshal queue, so a GUI thread that waits
            // synchronously on this document owner still runs it.
            bool installed = false;
            App::MainThreadSignalConfig::invoke(
                [&installed, &file] { installed = installTranslatorImpl(file); },
                /*blocking=*/true);
            return installed;
        }
        // Never use Qt::BlockingQueuedConnection: a document-owner caller would
        // stall while the GUI thread is waiting on the lane. Queue + future keeps
        // the wait on the caller without a blocking queued cross-thread invoke.
        auto promise = std::make_shared<std::promise<bool>>();
        auto future = promise->get_future();
        QMetaObject::invokeMethod(
            app,
            [promise, file]() {
                try {
                    promise->set_value(installTranslatorImpl(file));
                }
                catch (...) {
                    promise->set_exception(std::current_exception());
                }
            },
            Qt::QueuedConnection
        );
        return future.get();
    }

    bool removeTranslators(const std::vector<std::string>& filenames) const override
    {
        QCoreApplication* app = QCoreApplication::instance();
        if (!app || QThread::currentThread() == app->thread()) {
            return removeTranslatorsImpl(filenames);
        }

        std::optional<Base::PyGILStateRelease> release;
        if (Py_IsInitialized() && PyGILState_Check()) {
            release.emplace();
        }

        if (App::MainThreadSignalConfig::hasHooks()) {
            bool removed = false;
            App::MainThreadSignalConfig::invoke(
                [&removed, &filenames] { removed = removeTranslatorsImpl(filenames); },
                /*blocking=*/true);
            return removed;
        }
        auto promise = std::make_shared<std::promise<bool>>();
        auto future = promise->get_future();
        QMetaObject::invokeMethod(
            app,
            [promise, filenames]() {
                try {
                    promise->set_value(removeTranslatorsImpl(filenames));
                }
                catch (...) {
                    promise->set_exception(std::current_exception());
                }
            },
            Qt::QueuedConnection
        );
        return future.get();
    }
};

bool installTranslatorImpl(const std::string& filename)
{
    QCoreApplication* app = QCoreApplication::instance();
    if (!app) {
        return false;
    }

    auto translator = std::make_unique<QTranslator>(nullptr);
    if (!translator->load(QString::fromUtf8(filename.c_str()))) {
        return false;
    }

    if (!app->installTranslator(translator.get())) {
        return false;
    }

    std::lock_guard<std::mutex> lock(translatorsMutex);
    translatorsByFile[filename].push_back({std::move(translator)});
    return true;
}

bool removeTranslatorsImpl(const std::vector<std::string>& filenames)
{
    QCoreApplication* app = QCoreApplication::instance();
    if (!app) {
        return false;
    }

    std::vector<std::unique_ptr<QTranslator>> toRemove;
    {
        std::lock_guard<std::mutex> lock(translatorsMutex);
        for (const auto& filename : filenames) {
            auto it = translatorsByFile.find(filename);
            if (it == translatorsByFile.end()) {
                continue;
            }
            for (auto& entry : it->second) {
                toRemove.push_back(std::move(entry.translator));
            }
            translatorsByFile.erase(it);
        }
    }

    bool ok = true;
    for (const auto& t : toRemove) {
        ok &= app->removeTranslator(t.get());
    }
    return ok;
}

}  // namespace

namespace App
{

void installTranslationQtBridge()
{
    static bool installed = false;
    if (installed) {
        return;
    }
    installed = true;

    static QtTranslator qtTranslator;
    Base::registerServiceImplementation<Base::Translation::Translator>(&qtTranslator);
    Base::Translation::setTranslator(Base::provideService<Base::Translation::Translator>());
}

}  // namespace App
