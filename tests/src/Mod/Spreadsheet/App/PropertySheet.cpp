// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include "src/App/InitApplication.h"

#include <memory>
#include <ostream>
#include <stdexcept>

#include <App/Application.h>
#include <App/Document.h>
#include <App/Expression.h>
#include <App/ObjectIdentifier.h>
#include <App/Property.h>
#include <Mod/Spreadsheet/App/Sheet.h>
#include <Mod/Spreadsheet/App/PropertySheet.h>

class PropertySheetTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }
    void SetUp() override
    {
        _sheet = std::make_unique<Spreadsheet::Sheet>();
        _propertySheet = std::make_unique<Spreadsheet::PropertySheet>(_sheet.get());
    }
    void TearDown() override
    {
        _sheet.reset();
        _propertySheet.reset();
    }

    /// Get a non-owning pointer to the internal PropertySheet for this test
    Spreadsheet::PropertySheet* propertySheet()
    {
        return _propertySheet.get();
    }

private:
    std::unique_ptr<Spreadsheet::Sheet> _sheet;
    std::unique_ptr<Spreadsheet::PropertySheet> _propertySheet;
};

TEST_F(PropertySheetTest, isValidCellAddressNameValidNames)  // NOLINT
{
    std::vector<std::string> validAddressNames {"A1", "Z1024", "AA42", "ZZ4096"};
    for (const auto& name : validAddressNames) {
        EXPECT_TRUE(propertySheet()->isValidCellAddressName(name))
            << "\"" << name << "\" was not accepted as a cell name, and should be";
    }
}

TEST_F(PropertySheetTest, isValidCellAddressNameInvalidNames)  // NOLINT
{
    std::vector<std::string> invalidAddressNames {
        "Bork",
        "Bork_de_bork",
        "A",
        "42",
        "AAA1",     // Too many characters to start, AAA is not a valid column
        "ZZ123456"  // Too large a number to end, 123456 is not a valid row
    };
    for (const auto& name : invalidAddressNames) {
        EXPECT_FALSE(propertySheet()->isValidCellAddressName(name))
            << "\"" << name << "\" was accepted as a cell name, and should not be";
    }
}

TEST_F(PropertySheetTest, validAliases)  // NOLINT
{
    std::vector<std::string> validAliases {
        "Bork",
        "Bork_de_bork"
        "A",
        "AA123456"
    };
    for (const auto& name : validAliases) {
        EXPECT_TRUE(propertySheet()->isValidAlias(name))
            << "\"" << name << "\" was not accepted as an alias name, and should be";
    }
}

TEST_F(PropertySheetTest, invalidAliases)  // NOLINT
{
    std::vector<std::string>
        invalidAliases {"A1", "ZZ1234", "mm", "no spaces allowed", "\'NoLeadingQuotes"};

    for (const auto& name : invalidAliases) {
        EXPECT_FALSE(propertySheet()->isValidAlias(name))
            << "\"" << name << "\" was accepted as an alias name, and should not be";
    }
}

namespace
{
int liveTrackingExpressions = 0;

class TrackingExpression: public App::Expression
{
public:
    explicit TrackingExpression(const App::DocumentObject* owner)
        : App::Expression(owner)
    {
        ++liveTrackingExpressions;
    }

    ~TrackingExpression() override
    {
        --liveTrackingExpressions;
    }

    App::ExpressionPtr simplify() const override
    {
        return copy();
    }

protected:
    App::Expression* _copy() const override
    {
        return new TrackingExpression(owner);
    }

    void _toString(std::ostream& ss, bool, int) const override
    {
        ss << "1";
    }

    Py::Object _getPyValue() const override
    {
        return Py::Object();
    }
};

class ThrowingCopyExpression: public App::Expression
{
public:
    explicit ThrowingCopyExpression(const App::DocumentObject* owner)
        : App::Expression(owner)
    {}

    App::ExpressionPtr simplify() const override
    {
        return copy();
    }

protected:
    App::Expression* _copy() const override
    {
        throw std::runtime_error("cell copy failed");
    }

    void _toString(std::ostream&, bool, int) const override
    {}

    Py::Object _getPyValue() const override
    {
        return Py::Object();
    }
};
}  // namespace

TEST(PropertySheetCopyTest, FreesCopiedCellsWhenCellCopyThrows)
{
    tests::initApplication();
    const std::string docName =
        App::GetApplication().getUniqueDocumentName("PropertySheetCopyThrow");
    auto* doc = App::GetApplication().newDocument(docName.c_str());
    ASSERT_NE(doc, nullptr);
    auto* sheet = freecad_cast<Spreadsheet::Sheet*>(
        doc->addObject("Spreadsheet::Sheet", "Sheet")
    );
    ASSERT_NE(sheet, nullptr);

    std::map<App::ObjectIdentifier, App::ExpressionPtr> expressions;
    expressions.emplace(
        App::ObjectIdentifier(sheet, std::string("A1")),
        std::make_unique<TrackingExpression>(sheet)
    );
    expressions.emplace(
        App::ObjectIdentifier(sheet, std::string("B1")),
        std::make_unique<ThrowingCopyExpression>(sheet)
    );
    sheet->getCells()->setExpressions(std::move(expressions));

    const int beforeCopy = liveTrackingExpressions;
    ASSERT_EQ(beforeCopy, 1);
    std::unique_ptr<App::Property> copy;
    EXPECT_THROW(copy.reset(sheet->getCells()->Copy()), std::runtime_error);
    EXPECT_EQ(liveTrackingExpressions, beforeCopy);

    sheet->getCells()->clear();
    EXPECT_EQ(liveTrackingExpressions, 0);
    App::GetApplication().closeDocument(docName.c_str());
}
