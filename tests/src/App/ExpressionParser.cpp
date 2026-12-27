// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <numbers>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Base/Exception.h"
#include "Base/Quantity.h"
#include "Base/NumericFormatting.h"

#include "App/Application.h"
#include "App/Document.h"
#include "App/DocumentObject.h"
#include "App/Expression.h"
#include "App/ExpressionParser.h"
#include "App/PropertyLinks.h"
#include "App/PropertyStandard.h"
#include "App/PropertyUnits.h"

#include "src/App/InitApplication.h"
#include <src/TimeScale.h>

using namespace testing;

// the following two PrintTo functions are optional but provide for *much*
// nicer error messages and make debugging test failures much easier
namespace Base
{
void PrintTo(const Quantity& qty, std::ostream* os)
{
    *os << qty.toString(QuantityFormat(QuantityFormat::NumberFormat::Fixed));
}
}  // namespace Base

namespace boost
{
void PrintTo(const boost::any& e, std::ostream* os)
{
    *os << "any (";
    if (e.type() == typeid(Base::Quantity)) {
        const auto& qty = App::any_cast<const Base::Quantity>(e);
        *os << "Quantity=";
        PrintTo(qty, os);
    }
    else if (e.type() == typeid(double)) {
        *os << "double=" << App::any_cast<const double>(e);
    }
    else if (e.type() == typeid(long)) {
        *os << "long=" << App::any_cast<const long>(e);
    }
    else if (e.type() == typeid(std::string)) {
        *os << "string=\"" << App::any_cast<const std::string>(e) << "\"";
    }
    else if (e.type() == typeid(Base::ParserError)) {
        const auto& err = App::any_cast<const Base::ParserError>(e);
        *os << "ParserError=\"" << err.what() << "\"";
    }
    else {
        *os << "unknown type=" << e.type().name();
    }
    *os << ")";
}
}  // namespace boost

namespace App::ExpressionParser::Test
{

// Something that one thread waits for and another thread reports.
class Signal
{
public:
    void set()
    {
        {
            const std::lock_guard lock(mutex);
            isSet = true;
        }
        condition.notify_all();
    }

    // False when it was not reported in time. Only a hang should take that long.
    bool wait()
    {
        std::unique_lock lock(mutex);
        return condition.wait_for(lock, tests::scaledTimeout(std::chrono::seconds(30)), [this] {
            return isSet;
        });
    }

private:
    std::mutex mutex;
    std::condition_variable condition;
    bool isSet {false};
};

// An object that can stop a thread in the middle of the parser. When the parser has read a name,
// it makes an identifier that belongs to the owner of the expression and asks this owner for its
// type. The rest of the text has not been read then.
class StoppingOwner: public App::DocumentObject
{
public:
    Base::Type getTypeId() const override
    {
        if (const auto action = std::exchange(insideParser, {})) {
            action();
        }
        return App::DocumentObject::getTypeId();
    }

    // Called once, by the first thread that asks for the type.
    mutable std::function<void()> insideParser;
};

// Parses a text on its own thread and stops at the first name in it, until finish() is called.
// After that the same thread parses a second text, which starts with the state that the first
// one has left behind.
class HeldParse
{
public:
    static constexpr const char* nextText {"(2 + 3) * 4"};
    static constexpr const char* failure {"failure inside the parser"};

    enum class End
    {
        Normal,
        Exception
    };

    HeldParse(App::Document* document, std::string text, End end = End::Normal)
        : owner(new StoppingOwner)
        , text(std::move(text))
    {
        document->addObject(owner, "Owner");
        owner->addDynamicProperty("App::PropertyFloat", "Foo");
        owner->addDynamicProperty("App::PropertyFloat", "Bar");
        owner->insideParser = [this, end] {
            stopped.set();
            resumedInTime = resumed.wait();
            if (end == End::Exception) {
                throw Base::RuntimeError(failure);
            }
        };
        thread = std::thread([this] {
            result = parseText(this->text.c_str(), error);
            next = parseText(nextText, nextError);
        });
    }

    ~HeldParse()
    {
        finish();
    }

    HeldParse(const HeldParse&) = delete;
    HeldParse(HeldParse&&) = delete;
    HeldParse& operator=(const HeldParse&) = delete;
    HeldParse& operator=(HeldParse&&) = delete;

    bool waitUntilStopped()
    {
        return stopped.wait();
    }

    void finish()
    {
        resumed.set();
        if (thread.joinable()) {
            thread.join();
        }
    }

    // The checks below are for the time after finish().

    void expectOwnResult() const
    {
        SCOPED_TRACE(text);
        EXPECT_TRUE(resumedInTime);
        EXPECT_EQ(error, "");
        ASSERT_TRUE(result);
        EXPECT_EQ(result->toString(), text);
        EXPECT_EQ(result->getOwner(), owner);

        // This part was made after the stop.
        const auto* operation = freecad_cast<App::OperatorExpression*>(result.get());
        ASSERT_NE(operation, nullptr);
        EXPECT_EQ(operation->getRight()->getOwner(), owner);
        expectNextResult();
    }

    void expectFailure() const
    {
        SCOPED_TRACE(text);
        EXPECT_TRUE(resumedInTime);
        EXPECT_EQ(error, failure);
        EXPECT_FALSE(result);
        expectNextResult();
    }

private:
    App::ExpressionPtr parseText(const char* input, std::string& message) const
    {
        try {
            return App::ExpressionParser::parse(owner, input);
        }
        catch (const Base::Exception& e) {
            message = e.what();
        }
        return {};
    }

    void expectNextResult() const
    {
        EXPECT_EQ(nextError, "");
        ASSERT_TRUE(next);
        EXPECT_EQ(next->toString(), nextText);
    }

    StoppingOwner* owner;
    std::string text;
    Signal stopped;
    Signal resumed;
    bool resumedInTime {false};
    App::ExpressionPtr result;
    App::ExpressionPtr next;
    std::string error;
    std::string nextError;
    std::thread thread;
};

class ExpressionParserTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        docName = App::GetApplication().getUniqueDocumentName("test");
        thisDoc = App::GetApplication().newDocument(docName.c_str(), "testUser");
        thisObj = thisDoc->addObject("App::GeoFeature", "Sketch");
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(docName.c_str());
    }

    // clang-format off
    std::string doc_name() { return docName; }
    App::Document* this_doc() { return thisDoc; }
    App::DocumentObject* this_obj() { return thisObj; }
    // clang-format on

    Base::Quantity parse_expression_text_as_quantity(const char* expression_text)
    {
        const auto expression = parse(thisObj, expression_text);
        return App::any_cast<Base::Quantity>(expression->getValueAsAny());
    }

    Base::Quantity parse_user_input_as_quantity(
        const char* expressionText,
        const Base::NumericLocaleContext& formatting
    )
    {
        const auto expression = parseUserInput(thisObj, expressionText, formatting);
        return App::any_cast<Base::Quantity>(expression->getValueAsAny());
    }

    Base::Quantity parse_quantity_text_as_quantity(const char* quantity_text)
    {
        return Base::Quantity::parse(quantity_text);
    }

    boost::any parseExpr(const char* text)
    {
        try {
            const auto expression = parse(thisObj, text);
            ExpressionPtr simplified = expression->simplify();
            return simplified->getValueAsAny();
        }
        catch (const Base::ParserError& e) {
            return e;
        }
        catch (const Expression::Exception& e) {
            return e;
        }
        catch (const Base::ExpressionError& e) {
            return e;
        }
        catch (const Base::RuntimeError& e) {
            return e;
        }
        catch (const Base::Exception& e) {
            // provide a much friendlier error message before failing
            EXPECT_TRUE(false) << "Unexpected Base::Exception when parsing \"" << text
                               << "\": " << e.what();
            throw;
        }
    }

private:
    std::string docName;
    App::Document* thisDoc {};
    App::DocumentObject* thisObj {};
};

// clang-format off
static constexpr auto IsQuantity = [](auto m) { return AnyWith<Base::Quantity>(m); };
static constexpr auto IsDouble = [](auto m) { return AnyWith<double>(m); };
static constexpr auto IsLong = [](auto m) { return AnyWith<long>(m); };
static constexpr auto IsString = [](auto m) { return AnyWith<std::string>(m); };
static constexpr auto IsParserError = [](auto m) { return AnyWith<Base::ParserError>(m); };
static constexpr auto IsRuntimeError = [](auto m) { return AnyWith<Base::RuntimeError>(m); };
static constexpr auto IsExpressionException = [](auto m) { return AnyWith<Expression::Exception>(m); };
static constexpr auto IsExpressionError = [](auto m) { return AnyWith<Base::ExpressionError>(m); };
static Base::Quantity mm3(double val) { return Base::Quantity(val, Base::Unit::Volume); }
static Base::Quantity mm2(double val) { return Base::Quantity(val, Base::Unit::Area); }
static Base::Quantity mm(double val) { return Base::Quantity(val, Base::Unit::Length); }
// clang-format on

// https://github.com/FreeCAD/FreeCAD/issues/11965
TEST_F(ExpressionParserTest, functionPARSEQUANT)
{
    // clang-format off
    EXPECT_ANY_THROW(App::ExpressionParser::parse(this_obj(), "parsequant()")) << "should not parse empty";

    EXPECT_NO_THROW(App::ExpressionParser::parse(this_obj(), "parsequant(1 mm)")) << "should parse simple quantity";
    EXPECT_NO_THROW(App::ExpressionParser::parse(this_obj(), "parsequant(<<(1 + 2) m>>)")) << "should parse literal quantity";
    EXPECT_NO_THROW(App::ExpressionParser::parse(this_obj(), "parsequant(str(1 m + 2 mm))")) << "should parse str-function quantity";

    EXPECT_ANY_THROW(parse_quantity_text_as_quantity("parsequant(1 mm)")) << "should not treat parsequant-function as quantity";
    EXPECT_EQ(parse_quantity_text_as_quantity("1 mm"), parse_quantity_text_as_quantity("1 mm")) << "equality sanity check";
    EXPECT_NE(parse_quantity_text_as_quantity("1 mm"), parse_quantity_text_as_quantity("2 mm")) << "inequality sanity check";

    std::initializer_list<std::pair<const char*,const char*>> expression_vs_quantity_list = {
        // length
        { "1 mm", "1 mm" },
        { "parsequant(1 mm)", "1 mm" },
        { "parsequant(<<(1 + 2) m>>)", "3000 mm" },
        { "parsequant(str(1 m + 2 mm))", "1002 mm"},
        // angle
        { "10 deg", "10 deg" },
        { "parsequant(10 deg)", "10 deg" },
        { "parsequant(<<(10 + 20) deg>>)", "30 deg" },
        { "parsequant(str(10 deg + 20 deg))", "30 deg" },
        // mass
        { "10 g", "10 g" },
        { "parsequant(10 g)", "10 g" },
        { "parsequant(<<(10 + 20) kg>>)", "30000 g" },
        { "parsequant(str(10 kg + 20010 g))", "30.01 kg" },
    };

    for (const auto& [expression_text, quantity_text] : expression_vs_quantity_list) {
        auto expression_result = parse_expression_text_as_quantity(expression_text);
        auto quantity_result = parse_quantity_text_as_quantity(quantity_text);

        EXPECT_EQ(expression_result, quantity_result) << "mismatch:"
            " expression_text='" + std::string(expression_text) + "'"
            " quantity_text='" + std::string(quantity_text) + "'"
            " expression_representation='" + expression_result.getUserString() + "'"
            " quantity_representation='" + quantity_result.getUserString() + "'"
        ;
    }
    // clang-format on
}

TEST_F(ExpressionParserTest, isTokenAConstant)
{
    for (const auto& constant : {"pi", "e", "True", "False", "true", "false", "None"}) {
        EXPECT_TRUE(isTokenAConstant(constant))
            << "\"" << constant << "\" did not evaluate as a constant";
    }

    for (const auto& nonConstant : {"PI", "E", "TRUE", "FALSE", "NONE", "none"}) {
        EXPECT_FALSE(isTokenAConstant(nonConstant))
            << "\"" << nonConstant << "\" evaluated as a constant";
    }
}

TEST_F(ExpressionParserTest, simpleExpressionsParse)
{
    static constexpr auto IsMm = [](auto m) {
        return IsQuantity(mm(m));
    };

    EXPECT_THAT(parseExpr("0 mm"), IsMm(0));
    EXPECT_THAT(parseExpr("-5 mm"), IsMm(-5)) << "leading minus sign";
    EXPECT_THAT(parseExpr("+5 mm"), IsMm(5)) << "leading plus sign";
    EXPECT_THAT(parseExpr("1.25 mm"), IsMm(1.25)) << "decimal";
    EXPECT_THAT(parseExpr("1.0e3 mm"), IsMm(1000)) << "scientific notation";
    EXPECT_THAT(parseExpr("1mm + 1mm"), IsMm(2)) << "adding same units";
    EXPECT_THAT(parseExpr("5mm +- 1mm"), IsMm(4))
        << "adding same units with poorly separate negation sign";
    EXPECT_THAT(parseExpr("1mm * 3"), IsMm(3)) << "multiplying units by factor";
    EXPECT_THAT(parseExpr("1 m"), IsMm(1000)) << "different units";
    EXPECT_THAT(parseExpr("1 m + 25 mm"), IsMm(1025)) << "addition with unit conversion";
    EXPECT_THAT(parseExpr("(5mm + 1cm) / 3"), IsMm(5))
        << "parenthesised arithmetic with different units";

    EXPECT_THAT(parseExpr("10 deg"), IsQuantity(Base::Quantity(10, Base::Unit::Angle)))
        << "angle literal";
    EXPECT_THAT(parseExpr("360 deg + pi rad"), IsQuantity(Base::Quantity(540, Base::Unit::Angle)))
        << "mixed angle units";

    EXPECT_THAT(parseExpr("True mm"), IsQuantity(mm(1))) << "boolean constant treated as scalar";
}

TEST_F(ExpressionParserTest, expressionUserInputKeepsGroupingSeparateFromDecimals)
{
    const Base::NumericLocaleContext deDe {"de_DE", ",", ".", "+", "-", 3, 3, "0"};

    EXPECT_EQ(parse_user_input_as_quantity("1.234 mm", deDe), mm(1.234));
    EXPECT_EQ(parse_user_input_as_quantity("1,234 mm", deDe), mm(1.234));
}

TEST_F(ExpressionParserTest, groupedExpressionUsesLocaleGroupingPattern)
{
    const Base::NumericLocaleContext enUs {"en_US", ".", ",", "+", "-", 3, 3, "0"};
    const Base::NumericLocaleContext enIn {"en_IN", ".", ",", "+", "-", 3, 2, "0"};

    EXPECT_EQ(parse_user_input_as_quantity("12,345.67 mm", enUs), mm(12345.67));
    EXPECT_THROW(parse_user_input_as_quantity("12,34,567 mm", enUs), Base::ParserError);
    EXPECT_EQ(parse_user_input_as_quantity("12,34,567 mm", enIn), mm(1234567));
}

TEST_F(ExpressionParserTest, localizedInputPreservesDigitsInsideIdentifiers)
{
    const Base::NumericLocaleContext enUs {"en_US", ".", ",", "+", "-", 3, 3, "0"};
    auto* object = this_doc()->addObject("App::FeaturePython", "Box001");
    auto* length = freecad_cast<App::PropertyLength*>(
        object->addDynamicProperty("App::PropertyLength", "Length001")
    );
    ASSERT_NE(length, nullptr);
    length->setValue(3.0);

    EXPECT_EQ(parse_user_input_as_quantity("Box001.Length001 + 2 mm", enUs), mm(5));
}

TEST_F(ExpressionParserTest, functionArgumentsTakePrecedenceOverGrouping)
{
    const Base::NumericLocaleContext enUs {"en_US", ".", ",", "+", "-", 3, 3, "0"};
    const auto expression = parseUserInput(this_obj(), "pow(1,234)", enUs);
    const auto simplified = expression->simplify();

    EXPECT_THAT(simplified->getValueAsAny(), IsLong(1));
}

TEST_F(ExpressionParserTest, commaDecimalLocalesUseSemicolonsForArguments)
{
    const Base::NumericLocaleContext deDe {"de_DE", ",", ".", "+", "-", 3, 3, "0"};
    const auto decimalExpression = parseUserInput(this_obj(), "sqrt(1,234)", deDe);
    const auto decimal = decimalExpression->simplify();
    EXPECT_DOUBLE_EQ(App::any_cast<double>(decimal->getValueAsAny()), std::sqrt(1.234));

    const auto decimalThenArgument = parseUserInput(this_obj(), "pow(1,234;2)", deDe);
    const auto decimalPower = decimalThenArgument->simplify();
    EXPECT_DOUBLE_EQ(App::any_cast<double>(decimalPower->getValueAsAny()), 1.234 * 1.234);

    const auto argumentsExpression = parseUserInput(this_obj(), "pow(1;234)", deDe);
    const auto arguments = argumentsExpression->simplify();
    EXPECT_THAT(arguments->getValueAsAny(), IsLong(1));

    const auto spacedArgumentsExpression = parseUserInput(this_obj(), "pow(1, 234)", deDe);
    const auto spacedArguments = spacedArgumentsExpression->simplify();
    EXPECT_THAT(spacedArguments->getValueAsAny(), IsLong(1));

    const Base::NumericLocaleContext frFr {"fr_FR", ",", "\xE2\x80\xAF", "+", "-", 3, 3, "0"};
    const auto groupedDecimal = parseUserInput(
                                    this_obj(),
                                    "pow(1\xE2\x80\xAF"
                                    "234,5;2)",
                                    frFr
    )
                                    ->simplify();
    EXPECT_DOUBLE_EQ(App::any_cast<double>(groupedDecimal->getValueAsAny()), 1234.5 * 1234.5);
}

TEST_F(ExpressionParserTest, groupedParenthesizedExpressionsUseTheLocalePattern)
{
    const Base::NumericLocaleContext enUs {"en_US", ".", ",", "+", "-", 3, 3, "0"};

    EXPECT_EQ(parse_user_input_as_quantity("(12,345.67 mm)", enUs), mm(12345.67));
    const auto nested = parseUserInput(this_obj(), "pow((1,234.5), 2)", enUs)->simplify();
    EXPECT_DOUBLE_EQ(App::any_cast<double>(nested->getValueAsAny()), 1234.5 * 1234.5);
}

TEST_F(ExpressionParserTest, spaceGroupingAndSemicolonArgumentsRemainDistinct)
{
    const Base::NumericLocaleContext spaceGrouped {"space", ".", " ", "+", "-", 3, 3, "0"};

    const auto expression = parseUserInput(this_obj(), "pow(1 234; 2)", spaceGrouped)->simplify();
    EXPECT_THAT(expression->getValueAsAny(), IsLong(1522756));
}

TEST_F(ExpressionParserTest, commaFunctionArgumentsRemainArgumentsWithDecimalText)
{
    const Base::NumericLocaleContext enUs {"en_US", ".", ",", "+", "-", 3, 3, "0"};
    const auto expression = parseUserInput(this_obj(), "pow(1,234.5)", enUs);
    const auto simplified = expression->simplify();

    EXPECT_THAT(simplified->getValueAsAny(), IsLong(1));
}

TEST_F(ExpressionParserTest, userInputPreservesOpaqueStringLiterals)
{
    const Base::NumericLocaleContext enUs {"en_US", ".", ",", "+", "-", 3, 3, "0"};
    const auto expression = parseUserInput(this_obj(), "<<(12,345.67 mm)>>", enUs);
    const auto value = expression->simplify()->getValueAsAny();

    ASSERT_THAT(value, IsString(_));
    EXPECT_EQ(App::any_cast<std::string>(value), "(12,345.67 mm)");

    EXPECT_THROW(parseUserInput(this_obj(), "<<12,34,567", enUs), Base::ParserError);
}

TEST_F(ExpressionParserTest, badExpressionsDoNotParse)
{
    EXPECT_THAT(parseExpr("mm"), IsExpressionException(_))
        << "only units - cannot evaludate to a value";
    EXPECT_THAT(parseExpr("-"), IsParserError(_)) << "only operator";
    EXPECT_THAT(parseExpr("10 bogusunits"), IsParserError(_));
    EXPECT_THAT(parseExpr("1.25 mm kg"), IsParserError(_)) << "units separated by space";
    EXPECT_THAT(parseExpr("*1"), IsParserError(_)) << "operator then unit";
    EXPECT_THAT(parseExpr("sqrt"), IsRuntimeError(_))
        << "function without arguments fails ObjectIdentifier resolution";
    EXPECT_THAT(parseExpr("sqrt()"), IsParserError(_)) << "function with empty arguments";
    EXPECT_THAT(parseExpr("sqrt(1, 2)"), IsExpressionError(_))
        << "function with too many arguments";
}

TEST_F(ExpressionParserTest, expressionsWithMultiplyDivideParse)
{
    EXPECT_THAT(parseExpr("1 mm * 2 cm"), IsQuantity(mm2(20))) << "mixed-unit multiplication";
    EXPECT_THAT(parseExpr("2 cm * 1 mm"), IsQuantity(mm2(20))) << "multiplication commutativity";
    EXPECT_THAT(parseExpr("(1 m - 750 mm) * 3"), IsQuantity(mm(750)))
        << "binary arithmetic surrounded by another operator";
    EXPECT_THAT(parseExpr("(5 mm)^2"), IsQuantity(mm2(25)))
        << "power operator applied to parenthesised unit";
    EXPECT_THAT(
        parseExpr("24 V / (2 A)"),
        IsQuantity(Base::Quantity(12'000'000, Base::Unit::ElectricalResistance))
    ) << "division of electrical quantities";
}

TEST_F(ExpressionParserTest, expressionsWithUnitsMultipliedDontParse_LikelyBug)
{
    // https://github.com/FreeCAD/FreeCAD/issues/14471
    // https://github.com/FreeCAD/FreeCAD/issues/26470
    EXPECT_THAT(parseExpr("10 mm * kg"), IsParserError(_));
    EXPECT_THAT(parseExpr("1234000.00 mm*kg/s^2"), IsParserError(_));
}

TEST_F(ExpressionParserTest, dimensionlessExpressionsParseAsLongOrDouble)
{
    EXPECT_THAT(parseExpr("0"), IsLong(0)) << "bare zero parses as long";
    EXPECT_THAT(parseExpr("1 / 2"), IsDouble(0.5)) << "simple fraction parses as double";
    EXPECT_THAT(parseExpr("40 mm / (2 cm)"), IsLong(2.0))
        << "dimensionless ratio of like units parses as long";
}

TEST_F(ExpressionParserTest, expressionsWithFunctionsParse)
{
    EXPECT_THAT(parseExpr("sqrt(9 mm^2)"), IsQuantity(mm(3)))
        << "function invocation with unit exponent";
    EXPECT_THAT(parseExpr("pow(2 mm, 3)"), IsQuantity(mm3(8)))
        << "power function returning a cubic unit";
    EXPECT_THAT(parseExpr("sum(1 mm, 2 mm, 3 mm)"), IsQuantity(mm(6)))
        << "aggregate function operating on quantities";
    EXPECT_THAT(parseExpr("list(1 mm, 2 mm)[0]"), IsParserError(_))
        << "indexing into list-valued expression";
    EXPECT_THAT(parseExpr("<<(Line 1\\nLine 2)>>"), IsString("(Line 1\nLine 2)"))
        << "multiline literal string";
    EXPECT_THAT(parseExpr("atan2(1 mm, 1 mm)"), IsQuantity(Base::Quantity(45, Base::Unit::Angle)))
        << "trigonometric helper";
}

TEST_F(ExpressionParserTest, DISABLED_expressionsParseAsPyObjectWrapper)
{
    // PyObjectWrapper is internal to Expression.cpp, so we can't test for it
    // directly, even though some expressions return this
    // I've left this test here to document this fact, and as a way to ask for
    // help during code review on why this type exists / why it is private
    // The below all parse as PyObjectWrapper currently
    EXPECT_THAT(parseExpr("vector(1 mm, 2 mm, 3 mm)"), Not(IsParserError(_)))
        << "vector-valued expression of lengths";
    EXPECT_THAT(parseExpr("vector(1, 0, 0) * 5 mm"), Not(IsParserError(_)))
        << "mixed dimensionless and dimensional operands";
}

TEST_F(ExpressionParserTest, expressionsThatLookValidButDoNotParse)
{
    // Documenting current behaviour
    // Note, for some/all of these, it's not clear to me whether it's intended that
    // it doesn't parse
    EXPECT_THAT(parseExpr("pow(2, 3) * mm^3"), IsParserError(_))
        << "combining dimensionless math with explicit units";
    EXPECT_THAT(parseExpr("(vector(1 mm,2 mm,3 mm)[0]) * 2"), IsParserError(_))
        << "extract component before arithmetic";
}

TEST_F(ExpressionParserTest, canParseProperties)
{
    EXPECT_THAT(parseExpr("Placement.Base.x"), IsQuantity(mm(0)))
        << "self-reference to owning object's placement";

    this_obj()->addDynamicProperty("App::PropertyFloat", "Foo");
    EXPECT_THAT(parseExpr("Sketch.Foo"), IsDouble(0)) << "Property on object";

    this_obj()->addDynamicProperty("App::PropertyQuantity", "Bar");
    EXPECT_THAT(parseExpr("Sketch.Bar"), IsQuantity(Base::Quantity()))
        << "PropertyQuantity on object";

    this_obj()->addDynamicProperty("App::PropertyFloat", "W");
    this_obj()->addDynamicProperty("App::PropertyFloat", "H");
    EXPECT_THAT(parseExpr("Sketch.W"), IsDouble(0))
        << "property name that is also the watt unit";
    EXPECT_THAT(parseExpr("Sketch.H"), IsDouble(0))
        << "property name that is also the henry unit";

    auto* labelled = this_doc()->addObject("App::FeaturePython", "Dimensions");
    labelled->Label.setValue("Dims");
    labelled->addDynamicProperty("App::PropertyFloat", "Alias");
    EXPECT_THAT(parseExpr("<<Dims>>.Alias"), IsDouble(0))
        << "GUI-style object-label reference";
}

TEST_F(ExpressionParserTest, canParseMathPseudoModuleConstants)
{
    EXPECT_THAT(parseExpr("_math.pi"), IsDouble(DoubleEq(std::numbers::pi)));
    EXPECT_THAT(parseExpr("_math.e"), IsDouble(DoubleEq(std::numbers::e)));
    EXPECT_THAT(parseExpr("_math.pi * 2"), IsDouble(DoubleEq(2.0 * std::numbers::pi)));

    const auto piExpr = parse(this_obj(), "_math.pi");
    const auto reparsedPi = parse(this_obj(), piExpr->toString().c_str());
    EXPECT_THAT(reparsedPi->simplify()->getValueAsAny(), IsDouble(DoubleEq(std::numbers::pi)));

    const auto eExpr = parse(this_obj(), "_math.e");
    const auto reparsedE = parse(this_obj(), eExpr->toString().c_str());
    EXPECT_THAT(reparsedE->simplify()->getValueAsAny(), IsDouble(DoubleEq(std::numbers::e)));

    const Base::NumericLocaleContext deDe {"de_DE", ",", ".", "+", "-", 3, 3, "0"};
    EXPECT_THAT(
        parseUserInput(this_obj(), "_math.pi", deDe)->simplify()->getValueAsAny(),
        IsDouble(DoubleEq(std::numbers::pi))
    );
    EXPECT_THAT(
        parseUserInput(this_obj(), "_math.e", deDe)->simplify()->getValueAsAny(),
        IsDouble(DoubleEq(std::numbers::e))
    );
}

TEST_F(ExpressionParserTest, canParseConstantNamedPathComponents)
{
    auto addFloat = [](App::DocumentObject* obj, const char* name, double value) {
        auto* prop = freecad_cast<App::PropertyFloat*>(
            obj->addDynamicProperty("App::PropertyFloat", name)
        );
        ASSERT_NE(prop, nullptr);
        prop->setValue(value);
    };

    addFloat(this_obj(), "pi", 1.5);
    addFloat(this_obj(), "e", 2.5);
    addFloat(this_obj(), "None", 3.5);
    addFloat(this_obj(), "True", 4.5);
    addFloat(this_obj(), "False", 5.5);
    addFloat(this_obj(), "true", 6.5);
    addFloat(this_obj(), "false", 7.5);

    // object '.' path_component
    EXPECT_THAT(parseExpr("Sketch.pi"), IsDouble(1.5));
    EXPECT_THAT(parseExpr("Sketch.e"), IsDouble(2.5));
    EXPECT_THAT(parseExpr("Sketch.None"), IsDouble(3.5));
    EXPECT_THAT(parseExpr("Sketch.True"), IsDouble(4.5));
    EXPECT_THAT(parseExpr("Sketch.False"), IsDouble(5.5));
    EXPECT_THAT(parseExpr("Sketch.true"), IsDouble(6.5));
    EXPECT_THAT(parseExpr("Sketch.false"), IsDouble(7.5));

    // '.' path_component
    EXPECT_THAT(parseExpr(".pi"), IsDouble(1.5));
    EXPECT_THAT(parseExpr(".e"), IsDouble(2.5));
    EXPECT_THAT(parseExpr(".None"), IsDouble(3.5));
    EXPECT_THAT(parseExpr(".True"), IsDouble(4.5));
    EXPECT_THAT(parseExpr(".False"), IsDouble(5.5));
    EXPECT_THAT(parseExpr(".true"), IsDouble(6.5));
    EXPECT_THAT(parseExpr(".false"), IsDouble(7.5));

    // document '#' object '.' path_component
    EXPECT_THAT(parseExpr((doc_name() + "#Sketch.pi").c_str()), IsDouble(1.5));
    EXPECT_THAT(parseExpr((doc_name() + "#Sketch.e").c_str()), IsDouble(2.5));

    // indexable '.' path_component
    auto* target = this_doc()->addObject("App::FeaturePython", "Target");
    addFloat(target, "pi", 8.5);
    addFloat(target, "e", 9.5);
    auto* links = freecad_cast<App::PropertyLinkList*>(
        this_obj()->addDynamicProperty("App::PropertyLinkList", "Links")
    );
    ASSERT_NE(links, nullptr);
    links->setValues({target});
    EXPECT_THAT(parseExpr("Sketch.Links[0].pi"), IsDouble(8.5));
    EXPECT_THAT(parseExpr("Sketch.Links[0].e"), IsDouble(9.5));

    // Bare constants keep their constant semantics and canonical string form.
    EXPECT_THAT(parseExpr("pi"), IsDouble(DoubleEq(std::numbers::pi)));
    EXPECT_THAT(parseExpr("e"), IsDouble(DoubleEq(std::numbers::e)));
    EXPECT_THAT(parseExpr("pi rad"), IsQuantity(Base::Quantity(180.0, Base::Unit::Angle)));
    EXPECT_EQ(parse(this_obj(), "True")->toString(), "True");
    EXPECT_EQ(parse(this_obj(), "true")->toString(), "True");
    EXPECT_EQ(parse(this_obj(), "False")->toString(), "False");
    EXPECT_EQ(parse(this_obj(), "false")->toString(), "False");
    EXPECT_EQ(parse(this_obj(), "None")->toString(), "None");
    EXPECT_THAT(parseExpr("True ? 1 : 0"), IsLong(1));
    EXPECT_THAT(parseExpr("true ? 1 : 0"), IsLong(1));
    EXPECT_THAT(parseExpr("False ? 1 : 0"), IsLong(0));
    EXPECT_THAT(parseExpr("false ? 1 : 0"), IsLong(0));
    EXPECT_THAT(parseExpr("None ? 1 : 0"), IsLong(0));
}

// Documents are recomputed on worker threads while the GUI thread also reads expressions, so one
// thread can start to parse while another one is in the middle of a text. The next tests stop the
// threads at a known place in the parser, so each run has the same order of events.

// Scanner state: each thread reads the rest of its own text.
TEST_F(ExpressionParserTest, stoppedParsesReadTheirOwnText)
{
    for (const bool firstEndsFirst : {true, false}) {
        SCOPED_TRACE(firstEndsFirst);
        HeldParse first(this_doc(), "Foo * 3 + 25");
        ASSERT_TRUE(first.waitUntilStopped());
        HeldParse second(this_doc(), "Foo / 7 - 11");
        ASSERT_TRUE(second.waitUntilStopped());

        (firstEndsFirst ? first : second).finish();
        (firstEndsFirst ? second : first).finish();
        first.expectOwnResult();
        second.expectOwnResult();
    }
}

// Result isolation: the texts are equal, so only the owner tells whose result it is.
TEST_F(ExpressionParserTest, stoppedParsesKeepTheirOwnResult)
{
    for (const bool firstEndsFirst : {true, false}) {
        SCOPED_TRACE(firstEndsFirst);
        HeldParse first(this_doc(), "Foo + Bar");
        ASSERT_TRUE(first.waitUntilStopped());
        HeldParse second(this_doc(), "Foo + Bar");
        ASSERT_TRUE(second.waitUntilStopped());

        (firstEndsFirst ? first : second).finish();
        (firstEndsFirst ? second : first).finish();
        first.expectOwnResult();
        second.expectOwnResult();
    }
}

// Complete calls of every kind, from start to end, while another thread is inside the parser.
TEST_F(ExpressionParserTest, completeCallsLeaveAStoppedParseAlone)
{
    HeldParse held(this_doc(), "Foo * 3 + 25");
    ASSERT_TRUE(held.waitUntilStopped());

    const std::string text {"(7 + 10) * 2"};
    EXPECT_EQ(App::ExpressionParser::parse(this_obj(), text.c_str())->toString(), text);
    EXPECT_EQ(App::ExpressionParser::tokenize(text).size(), 7);
    EXPECT_EQ(App::ExpressionParser::parseUnit(this_obj(), "mm")->getUnit(), Base::Unit::Length);

    held.finish();
    held.expectOwnResult();
}

// Exception recovery: a text with an error on one thread, a good text on the other one.
TEST_F(ExpressionParserTest, syntaxErrorLeavesAStoppedParseAlone)
{
    HeldParse held(this_doc(), "Foo * 3 + 25");
    ASSERT_TRUE(held.waitUntilStopped());

    EXPECT_THROW(App::ExpressionParser::parse(this_obj(), "3 + * 4"), Base::ParserError);
    const std::string text {"(7 + 10) * 2"};
    EXPECT_EQ(App::ExpressionParser::parse(this_obj(), text.c_str())->toString(), text);

    held.finish();
    held.expectOwnResult();
}

// Exception recovery: the exception leaves the parser in the middle of a text.
TEST_F(ExpressionParserTest, exceptionInsideTheParserLeavesAStoppedParseAlone)
{
    HeldParse good(this_doc(), "Foo * 3 + 25");
    ASSERT_TRUE(good.waitUntilStopped());
    HeldParse bad(this_doc(), "Foo / 7 - 11", HeldParse::End::Exception);
    ASSERT_TRUE(bad.waitUntilStopped());

    bad.finish();
    bad.expectFailure();
    good.finish();
    good.expectOwnResult();
}

// The quantity parser calls nothing that a test could stop. One thread therefore parses a very
// long text, and only calls that begin and end while it is busy with it are counted.
TEST_F(ExpressionParserTest, completeQuantityCallsLeaveALongerOneAlone)
{
    constexpr int enoughCalls {100};
    constexpr int mostTerms {2'000'000};
    int calls {0};
    for (int terms = 10'000; calls < enoughCalls && terms <= mostTerms; terms *= 4) {
        SCOPED_TRACE(terms);
        std::string text {"1"};
        for (int term = 1; term < terms; ++term) {
            text += "+1";
        }
        text += " mm";

        std::atomic<bool> busy {false};
        std::atomic<bool> done {false};
        Base::Quantity longResult;
        std::string error;
        std::thread thread([&] {
            busy = true;
            try {
                longResult = Base::Quantity::parse(text);
            }
            catch (const Base::Exception& e) {
                error = e.what();
            }
            busy = false;
            done = true;
        });

        int wrong {0};
        calls = 0;
        while (!done) {
            const bool busyBefore = busy;
            const bool withError = calls % 2 == 1;
            bool right {false};
            try {
                const auto quantity = Base::Quantity::parse(withError ? "7 + * 3 kg" : "7 kg");
                right = !withError && quantity == Base::Quantity(7, Base::Unit::Mass);
            }
            catch (const Base::ParserError&) {
                right = withError;
            }
            if (!right) {
                ++wrong;
            }
            if (busyBefore && busy) {
                ++calls;
            }
        }
        thread.join();

        EXPECT_EQ(wrong, 0);
        EXPECT_EQ(error, "");
        EXPECT_EQ(longResult, Base::Quantity(terms, Base::Unit::Length));
        if (HasFailure()) {
            return;
        }
    }
    EXPECT_GE(calls, enoughCalls) << "the long text was not long enough";
}

// The same without control over the order of events, many times.
// two threads can be inside the parser at the same time.
TEST_F(ExpressionParserTest, threadsCanParseAtTheSameTime)
{
    constexpr int threadCount {4};
    constexpr int rounds {2000};
    std::atomic<int> wrong {0};
    std::atomic<bool> start {false};
    std::vector<std::thread> threads;
    for (int id = 1; id <= threadCount; ++id) {
        threads.emplace_back([id, &wrong, &start] {
            const std::string text = "(" + std::to_string(id) + " + 10) * 2";
            while (!start) {
                std::this_thread::yield();
            }
            for (int round = 0; round < rounds; ++round) {
                try {
                    const auto tokens = App::ExpressionParser::tokenize(text);
                    const auto expression = App::ExpressionParser::parse(nullptr, text.c_str());
                    if (tokens.size() != 7 || !expression || expression->toString() != text) {
                        ++wrong;
                    }
                }
                catch (...) {
                    ++wrong;
                }
            }
        });
    }
    start = true;
    for (auto& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(wrong, 0);
}

TEST_F(ExpressionParserTest, threadsCanParseQuantitiesAtTheSameTime)
{
    constexpr int threadCount {4};
    constexpr int rounds {2000};
    std::atomic<int> wrong {0};
    std::atomic<bool> start {false};
    std::vector<std::thread> threads;
    for (int id = 1; id <= threadCount; ++id) {
        threads.emplace_back([id, &wrong, &start] {
            const std::string text = std::to_string(id) + " mm";
            while (!start) {
                std::this_thread::yield();
            }
            for (int round = 0; round < rounds; ++round) {
                try {
                    const auto quantity = Base::Quantity::parse(text);
                    if (quantity.getValue() != id || quantity.getUnit() != Base::Unit::Length) {
                        ++wrong;
                    }
                }
                catch (...) {
                    ++wrong;
                }
            }
        });
    }
    start = true;
    for (auto& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(wrong, 0);
}

}  // namespace App::ExpressionParser::Test
