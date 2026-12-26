// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

// Internal cross-module interface. Handles retain no Document pointer; callers
// may use one only while the matching Admission remains alive. An Admission
// must be destroyed on the thread that acquired it.
#include "CollaborationRegistry.h"

#include <FCGlobal.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace App
{
class Application;
class Document;
namespace Internal
{
class DocumentLifetimeAdmission;

class AppExport DocumentLifetimeHandle
{
    friend class ::App::Application;

public:
    [[nodiscard]] static std::vector<DocumentLifetimeHandle> snapshot(Application& application);
    [[nodiscard]] static std::optional<DocumentLifetimeHandle> lookup(
        const Application& application, std::string_view name);
    [[nodiscard]] static std::optional<DocumentLifetimeHandle> active(
        const Application& application);
    [[nodiscard]] const std::string& name() const noexcept;
    [[nodiscard]] std::unique_ptr<DocumentLifetimeAdmission> admit(
        std::optional<DocumentIdentity> expected = std::nullopt) const;

private:
    struct Impl;
    explicit DocumentLifetimeHandle(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl;
};

class AppExport DocumentLifetimeAdmission
{
public:
    ~DocumentLifetimeAdmission();
    DocumentLifetimeAdmission(const DocumentLifetimeAdmission&) = delete;
    DocumentLifetimeAdmission& operator=(const DocumentLifetimeAdmission&) = delete;
    [[nodiscard]] Document* document() const noexcept;
    [[nodiscard]] const DocumentIdentity& identity() const noexcept;
    [[nodiscard]] bool sealed() const;

private:
    struct Impl;
    explicit DocumentLifetimeAdmission(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl;
    friend class DocumentLifetimeHandle;
};

}  // namespace Internal
}  // namespace App
