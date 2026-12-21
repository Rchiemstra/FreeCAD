// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <zipios++/zipfile.h>
#include <zipios++/zipoutputstream.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/FeatureTest.h>
#include <Base/Console.h>
#include <Base/ConsoleObserver.h>
#include <Base/FileInfo.h>
#include <Base/Persistence.h>
#include <Base/Writer.h>
#include <src/App/InitApplication.h>
#include <src/TempDirectory.h>

namespace
{

bool contains(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

std::string readTextFile(const std::string& path)
{
    std::ifstream stream(path, std::ios::in | std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

bool hasArchiveEntry(const std::string& path, const std::string& name)
{
    try {
        zipios::ZipFile archive(path);
        auto entry = archive.getEntry(name);
        return entry && entry->isValid();
    }
    catch (...) {
        return false;
    }
}

std::string readArchiveEntry(const std::string& path, const std::string& name)
{
    zipios::ZipFile archive(path);
    auto entry = archive.getEntry(name);
    if (!entry || !entry->isValid()) {
        return {};
    }
    std::unique_ptr<std::istream> stream(archive.getInputStream(entry));
    if (!stream) {
        return {};
    }
    return {std::istreambuf_iterator<char>(*stream), std::istreambuf_iterator<char>()};
}

void replaceArchiveEntries(
    const std::string& path,
    const std::vector<std::pair<std::string, std::string>>& entries)
{
    const std::string temporary = path + ".rewrite";
    {
        zipios::ZipFile archive(path);
        zipios::ZipOutputStream output(temporary);
        output.setLevel(6);
        for (const auto& entry : archive.entries()) {
            const std::string name = entry->getName();
            bool replaced = false;
            for (const auto& [extraName, extraData] : entries) {
                static_cast<void>(extraData);
                if (extraName == name) {
                    replaced = true;
                    break;
                }
            }
            if (replaced) {
                continue;
            }
            std::unique_ptr<std::istream> stream(archive.getInputStream(entry));
            const std::string data {
                std::istreambuf_iterator<char>(*stream),
                std::istreambuf_iterator<char>()
            };
            output.putNextEntry(name);
            output.write(data.data(), static_cast<std::streamsize>(data.size()));
            output.closeEntry();
        }
        for (const auto& [name, data] : entries) {
            output.putNextEntry(name);
            output.write(data.data(), static_cast<std::streamsize>(data.size()));
            output.closeEntry();
        }
        output.close();
    }
    Base::FileInfo original(path.c_str());
    ASSERT_TRUE(original.deleteFile());
    Base::FileInfo temporaryFile(temporary.c_str());
    ASSERT_TRUE(temporaryFile.renameFile(path.c_str()));
}

std::string colorProviderBody(const std::string& materialFile, const std::string& colorFile)
{
    return "            <Properties Count=\"3\">\n"
           "                <Property name=\"ShapeAppearance\" type=\"App::PropertyMaterialList\">\n"
           "                    <MaterialList file=\""
        + materialFile
        + "\" version=\"3\"/>\n"
          "                </Property>\n"
          "                <Property name=\"LineColorArray\" type=\"App::PropertyColorList\">\n"
          "                    <ColorList file=\""
        + colorFile
        + "\"/>\n"
          "                </Property>\n"
          "                <Property name=\"PointColorArray\" type=\"App::PropertyColorList\">\n"
          "                    <ColorList file=\"\"/>\n"
          "                </Property>\n"
          "            </Properties>\n";
}

std::string makeGuiDocument(const std::vector<std::pair<std::string, std::string>>& providers)
{
    std::string xml = "<?xml version='1.0' encoding='utf-8'?>\n"
                      "<Document SchemaVersion=\"1\" HasExpansion=\"1\">\n"
                      "    <ViewProviderData Count=\""
        + std::to_string(providers.size()) + "\">\n";
    for (const auto& [name, body] : providers) {
        xml += "        <ViewProvider name=\"" + name
            + "\" expanded=\"0\" treeRank=\"0\">\n" + body + "        </ViewProvider>\n";
    }
    xml += "    </ViewProviderData>\n"
           "    <Camera settings=\"\"/>\n"
           "</Document>\n";
    return xml;
}

class ReplacementGuiDocument final: public Base::Persistence
{
public:
    explicit ReplacementGuiDocument(std::string content)
        : content(std::move(content))
    {}

    unsigned int getMemSize() const override
    {
        return static_cast<unsigned int>(content.size());
    }
    void Save(Base::Writer&) const override
    {}
    void Restore(Base::XMLReader&) override
    {}
    void SaveDocFile(Base::Writer& writer) const override
    {
        writer.Stream().write(content.data(), static_cast<std::streamsize>(content.size()));
    }

private:
    std::string content;
};

class DocumentGuiPreservationTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        directory = std::make_unique<tests::TempDirectory>("gui_preservation");
        path = directory->string() + "/model.FCStd";
    }

    void TearDown() override
    {
        closeDocument();
        directory.reset();
    }

    App::Document* openDocument(const std::string& file)
    {
        closeDocument();
        document = App::GetApplication().openDocument(file.c_str());
        EXPECT_NE(document, nullptr);
        return document;
    }

    void closeDocument()
    {
        if (document) {
            App::GetApplication().closeDocument(document->getName());
            document = nullptr;
        }
    }

    void createSourceDocument(
        const std::vector<std::pair<std::string, std::string>>& extraEntries,
        bool twoObjects = false)
    {
        auto& app = App::GetApplication();
        const std::string name = app.getUniqueDocumentName("GuiPreserveSource");
        App::Document* source = app.newDocument(name.c_str(), "test");
        ASSERT_NE(source, nullptr);
        auto* box = source->addObject<App::FeatureTest>("ColorBox");
        ASSERT_NE(box, nullptr);
        box->ColourList.setValues({Base::Color(1.0F, 0.0F, 0.0F), Base::Color(0.0F, 1.0F, 0.0F)});
        if (twoObjects) {
            auto* other = source->addObject<App::FeatureTest>("OtherBox");
            ASSERT_NE(other, nullptr);
            other->Integer.setValue(7);
        }
        const bool saved = source->saveAs(path.c_str());
        app.closeDocument(name.c_str());
        ASSERT_TRUE(saved);
        replaceArchiveEntries(path, extraEntries);
    }

    std::unique_ptr<tests::TempDirectory> directory;
    std::string path;
    App::Document* document {nullptr};
};

}  // namespace

TEST_F(DocumentGuiPreservationTest, consoleSaveCarriesGuiDocumentFilesAndThumbnail)
{
    const std::string guiXml = makeGuiDocument(
        {{"ColorBox", colorProviderBody("ShapeAppearance", "LineColorArray")}});
    std::string shapeData = "shape";
    shapeData.push_back('\0');
    shapeData += "appearance\r\n";
    const std::string lineData("\x00\x01\x02\xff", 4);
    const std::string thumbnailData("\x89PNG\r\n\x1a\nthumbnail", 17);
    createSourceDocument({
        {"GuiDocument.xml", guiXml},
        {"ShapeAppearance", shapeData},
        {"LineColorArray", lineData},
        {"thumbnails/Thumbnail.png", thumbnailData},
    });

    auto* doc = openDocument(path);
    ASSERT_NE(doc, nullptr);
    auto* box = dynamic_cast<App::FeatureTest*>(doc->getObject("ColorBox"));
    ASSERT_NE(box, nullptr);
    box->Integer.setValue(1234);

    const auto outcome = doc->saveWithOutcome();
    ASSERT_TRUE(outcome.succeeded());
    EXPECT_TRUE(outcome.warnings.empty());
    EXPECT_TRUE(hasArchiveEntry(path, "GuiDocument.xml"));
    EXPECT_EQ(readArchiveEntry(path, "GuiDocument.xml"), guiXml);
    EXPECT_EQ(readArchiveEntry(path, "ShapeAppearance"), shapeData);
    EXPECT_EQ(readArchiveEntry(path, "LineColorArray"), lineData);
    EXPECT_EQ(readArchiveEntry(path, "thumbnails/Thumbnail.png"), thumbnailData);
    EXPECT_TRUE(contains(readArchiveEntry(path, "Document.xml"), "1234"));
}

TEST_F(DocumentGuiPreservationTest, saveAsAndSaveCopyCarryGuiDataAndLaterSavesKeepIt)
{
    const std::string guiXml = makeGuiDocument(
        {{"ColorBox", colorProviderBody("ShapeAppearance", "LineColorArray")}});
    const std::string shapeData = "shape-appearance-data";
    createSourceDocument({
        {"GuiDocument.xml", guiXml},
        {"ShapeAppearance", shapeData},
        {"LineColorArray", "line-colors"},
    });

    auto* doc = openDocument(path);
    ASSERT_NE(doc, nullptr);
    auto* box = dynamic_cast<App::FeatureTest*>(doc->getObject("ColorBox"));
    ASSERT_NE(box, nullptr);

    const std::string copyPath = directory->string() + "/copy.FCStd";
    const auto copyOutcome = doc->saveCopyWithOutcome(copyPath.c_str());
    ASSERT_TRUE(copyOutcome.succeeded());
    EXPECT_EQ(readArchiveEntry(copyPath, "GuiDocument.xml"), guiXml);
    EXPECT_EQ(readArchiveEntry(copyPath, "ShapeAppearance"), shapeData);

    const std::string asPath = directory->string() + "/saved-as.FCStd";
    box->Integer.setValue(77);
    const auto saveAsOutcome = doc->saveAsWithOutcome(asPath.c_str(), false);
    ASSERT_TRUE(saveAsOutcome.succeeded());
    EXPECT_EQ(readArchiveEntry(asPath, "GuiDocument.xml"), guiXml);
    EXPECT_EQ(readArchiveEntry(asPath, "ShapeAppearance"), shapeData);

    box->Integer.setValue(78);
    const auto saveOutcome = doc->saveWithOutcome();
    ASSERT_TRUE(saveOutcome.succeeded());
    EXPECT_EQ(readArchiveEntry(asPath, "GuiDocument.xml"), guiXml);
    EXPECT_EQ(readArchiveEntry(asPath, "ShapeAppearance"), shapeData);
    EXPECT_EQ(readArchiveEntry(asPath, "LineColorArray"), "line-colors");
}

TEST_F(DocumentGuiPreservationTest, consoleSaveDropsGuiEntriesForDeletedObjects)
{
    const std::string colorBody = colorProviderBody("ShapeAppearance", "LineColorArray");
    const std::string otherBody = colorProviderBody("ShapeAppearance1", "PointColorArray");
    const std::string guiXml = makeGuiDocument({
        {"ColorBox", colorBody},
        {"OtherBox", otherBody},
    });
    createSourceDocument({
        {"GuiDocument.xml", guiXml},
        {"ShapeAppearance", "color-appearance"},
        {"LineColorArray", "line-colors"},
        {"ShapeAppearance1", "other-appearance"},
        {"PointColorArray", "point-colors"},
    }, true);

    auto* doc = openDocument(path);
    ASSERT_NE(doc, nullptr);
    doc->removeObject("OtherBox");
    auto* box = dynamic_cast<App::FeatureTest*>(doc->getObject("ColorBox"));
    ASSERT_NE(box, nullptr);
    box->Integer.setValue(12);

    const auto outcome = doc->saveWithOutcome();
    ASSERT_TRUE(outcome.succeeded());
    EXPECT_TRUE(outcome.warnings.empty());
    const std::string savedGui = readArchiveEntry(path, "GuiDocument.xml");
    EXPECT_TRUE(contains(savedGui, "name=\"ColorBox\""));
    EXPECT_FALSE(contains(savedGui, "OtherBox"));
    EXPECT_TRUE(contains(savedGui, "Count=\"1\""));
    EXPECT_TRUE(contains(savedGui, colorBody));
    EXPECT_EQ(readArchiveEntry(path, "ShapeAppearance"), "color-appearance");
    EXPECT_EQ(readArchiveEntry(path, "LineColorArray"), "line-colors");
    EXPECT_FALSE(hasArchiveEntry(path, "ShapeAppearance1"));
    EXPECT_FALSE(hasArchiveEntry(path, "PointColorArray"));
}

TEST_F(DocumentGuiPreservationTest, warnsAndOmitsGuiDataWhenReferencedFileIsMissing)
{
    const std::string guiXml = makeGuiDocument(
        {{"ColorBox", colorProviderBody("ShapeAppearance", "LineColorArray")}});
    createSourceDocument({
        {"GuiDocument.xml", guiXml},
        {"LineColorArray", "lines"},
    });
    auto* doc = openDocument(path);
    ASSERT_NE(doc, nullptr);
    auto* box = dynamic_cast<App::FeatureTest*>(doc->getObject("ColorBox"));
    ASSERT_NE(box, nullptr);
    box->Integer.setValue(9);

    const std::string logPath = directory->string() + "/console.log";
    App::DocumentSaveOutcome outcome;
    {
        Base::ConsoleObserverFile log(logPath.c_str());
        Base::Console().attachObserver(&log);
        outcome = doc->saveWithOutcome();
        Base::Console().detachObserver(&log);
    }

    ASSERT_TRUE(outcome.succeeded());
    ASSERT_FALSE(outcome.warnings.empty());
    EXPECT_TRUE(contains(outcome.warnings.front(), "ShapeAppearance"));
    EXPECT_FALSE(hasArchiveEntry(path, "GuiDocument.xml"));
    EXPECT_TRUE(contains(readTextFile(logPath), "Cannot preserve GUI display data"));
}

TEST_F(DocumentGuiPreservationTest, warnsWhenSourceFileIsMissingAtSaveAs)
{
    const std::string guiXml = makeGuiDocument(
        {{"ColorBox", colorProviderBody("ShapeAppearance", "LineColorArray")}});
    createSourceDocument({
        {"GuiDocument.xml", guiXml},
        {"ShapeAppearance", "colors"},
        {"LineColorArray", "lines"},
    });
    auto* doc = openDocument(path);
    ASSERT_NE(doc, nullptr);
    auto* box = dynamic_cast<App::FeatureTest*>(doc->getObject("ColorBox"));
    ASSERT_NE(box, nullptr);
    box->Integer.setValue(10);
    ASSERT_TRUE(Base::FileInfo(path.c_str()).deleteFile());

    const std::string target = directory->string() + "/new.FCStd";
    const auto outcome = doc->saveAsWithOutcome(target.c_str(), false);
    ASSERT_TRUE(outcome.succeeded());
    ASSERT_FALSE(outcome.warnings.empty());
    EXPECT_TRUE(contains(outcome.warnings.front(), "not available"));
    EXPECT_FALSE(hasArchiveEntry(target, "GuiDocument.xml"));
}

TEST_F(DocumentGuiPreservationTest, warnsWhenSourceArchiveIsCorrupt)
{
    const std::string guiXml = makeGuiDocument(
        {{"ColorBox", colorProviderBody("ShapeAppearance", "LineColorArray")}});
    createSourceDocument({
        {"GuiDocument.xml", guiXml},
        {"ShapeAppearance", "colors"},
        {"LineColorArray", "lines"},
    });
    auto* doc = openDocument(path);
    ASSERT_NE(doc, nullptr);
    auto* box = dynamic_cast<App::FeatureTest*>(doc->getObject("ColorBox"));
    ASSERT_NE(box, nullptr);
    box->Integer.setValue(11);

    {
        std::ofstream corrupt(path, std::ios::out | std::ios::binary | std::ios::trunc);
        corrupt << "this is not a zip archive";
    }

    const std::string target = directory->string() + "/after-corrupt.FCStd";
    const auto outcome = doc->saveAsWithOutcome(target.c_str(), false);
    ASSERT_TRUE(outcome.succeeded());
    ASSERT_FALSE(outcome.warnings.empty());
    EXPECT_TRUE(contains(outcome.warnings.front(), "could not be read"));
    EXPECT_FALSE(hasArchiveEntry(target, "GuiDocument.xml"));
}

TEST_F(DocumentGuiPreservationTest, warnsWhenReferencedEntryConflictsWithDocumentFile)
{
    const std::string guiXml = "<?xml version='1.0' encoding='utf-8'?>\n"
                               "<Document SchemaVersion=\"1\">\n"
                               "    <ViewProviderData Count=\"1\">\n"
                               "        <ViewProvider name=\"ColorBox\" expanded=\"0\" treeRank=\"0\">\n"
                               "            <Properties Count=\"1\">\n"
                               "                <Property name=\"LineColorArray\" type=\"App::PropertyColorList\">\n"
                               "                    <ColorList file=\"ColourList\"/>\n"
                               "                </Property>\n"
                               "            </Properties>\n"
                               "        </ViewProvider>\n"
                               "    </ViewProviderData>\n"
                               "    <Camera settings=\"\"/>\n"
                               "</Document>\n";
    createSourceDocument({{"GuiDocument.xml", guiXml}});
    auto* doc = openDocument(path);
    ASSERT_NE(doc, nullptr);
    auto* box = dynamic_cast<App::FeatureTest*>(doc->getObject("ColorBox"));
    ASSERT_NE(box, nullptr);
    box->Integer.setValue(13);

    const auto outcome = doc->saveWithOutcome();
    ASSERT_TRUE(outcome.succeeded());
    ASSERT_FALSE(outcome.warnings.empty());
    EXPECT_TRUE(contains(outcome.warnings.front(), "already being written"));
    EXPECT_FALSE(hasArchiveEntry(path, "GuiDocument.xml"));
}

TEST_F(DocumentGuiPreservationTest, rejectsMalformedOrUnsafeGuiDocumentWithWarning)
{
    const std::string validBody = colorProviderBody("ShapeAppearance", "LineColorArray");
    const std::vector<std::pair<std::string, std::string>> cases {
        {makeGuiDocument({{"ColorBox", validBody}}).substr(
             0, makeGuiDocument({{"ColorBox", validBody}}).find("</ViewProviderData>")),
         "missing ViewProviderData end tag"},
        {"<Document SchemaVersion=\"1\"><ViewProviderData Count=\"0\"",
         "unterminated ViewProviderData start tag"},
        {"<Document SchemaVersion=\"1\"><ViewProviderData Count=\"0\">"
         "<ViewProvider expanded=\"0\"></ViewProvider>"
         "</ViewProviderData><Camera/></Document>",
         "invalid ViewProvider start tag"},
        {"<Document SchemaVersion=\"1\"><ViewProviderData Count=\"1\">"
         "<ViewProvider expanded=\"0\">name=\"ColorBox\"</ViewProvider>"
         "</ViewProviderData><Camera/></Document>",
         "invalid ViewProvider start tag"},
        {"<Document SchemaVersion=\"1\"><ViewProviderData Count=\"1\">"
         "<ViewProvider name=\"ColorBox><Properties name=\"X\"/></ViewProvider>"
         "</ViewProviderData><Camera/></Document>",
         "invalid ViewProvider start tag"},
        {"<Document SchemaVersion=\"1\"><ViewProviderData Count=\"1\">"
         "<ViewProvider name=\"ColorBox expanded=\"0\"</ViewProviderData>"
         "<Camera/></Document>",
         "invalid ViewProvider start tag"},
        {"<Document SchemaVersion=\"1\"><ViewProviderData Count=\"1\">"
         "<ViewProvider name=\"ColorBox></ViewProvider></ViewProviderData>"
         "<Camera/></Document>",
         "invalid ViewProvider start tag"},
        {"<Document SchemaVersion=\"1\"><ViewProviderData Count=\"1\">"
         "<ViewProvider name=\"ColorBox\" expanded=\"0\">"
         "<Properties/></ViewProviderData><Camera/></Document>",
         "unterminated ViewProvider element"},
        {"<Document SchemaVersion=\"1\"><ViewProviderData Count=\"1\">"
         "<ViewProvider name=\"ColorBox\" expanded=\"0\">"
         "<Properties><ColorList file=\"Document.xml\"/></Properties>"
         "</ViewProvider></ViewProviderData><Camera/></Document>",
         "reserved archive entry"},
        {"<Document SchemaVersion=\"1\"><ViewProviderData Count=\"0\"></ViewProviderData>"
         "<Broken></Document>",
         "not valid XML"},
    };

    for (std::size_t index = 0; index < cases.size(); ++index) {
        closeDocument();
        directory = std::make_unique<tests::TempDirectory>("gui_preservation_bad");
        path = directory->string() + "/model.FCStd";
        createSourceDocument({
            {"GuiDocument.xml", cases[index].first},
            {"ShapeAppearance", "colors"},
            {"LineColorArray", "lines"},
        });
        auto* doc = openDocument(path);
        ASSERT_NE(doc, nullptr);
        auto* box = dynamic_cast<App::FeatureTest*>(doc->getObject("ColorBox"));
        ASSERT_NE(box, nullptr);
        box->Integer.setValue(20 + static_cast<int>(index));
        const auto outcome = doc->saveWithOutcome();
        ASSERT_TRUE(outcome.succeeded());
        ASSERT_FALSE(outcome.warnings.empty());
        EXPECT_TRUE(contains(outcome.warnings.front(), cases[index].second))
            << "case " << index << ": " << outcome.warnings.front();
        EXPECT_FALSE(hasArchiveEntry(path, "GuiDocument.xml"));
    }
}

TEST_F(DocumentGuiPreservationTest, rejectsDeletedObjectDocumentWithoutCountAttribute)
{
    const std::string colorBody = colorProviderBody("ShapeAppearance", "LineColorArray");
    const std::string otherBody = colorProviderBody("ShapeAppearance1", "PointColorArray");
    std::string guiXml = makeGuiDocument({
        {"ColorBox", colorBody},
        {"OtherBox", otherBody},
    });
    const auto countPos = guiXml.find("Count=\"2\"");
    ASSERT_NE(countPos, std::string::npos);
    guiXml.erase(countPos, std::string("Count=\"2\"").size());
    createSourceDocument({
        {"GuiDocument.xml", guiXml},
        {"ShapeAppearance", "colors"},
        {"LineColorArray", "lines"},
        {"ShapeAppearance1", "other-colors"},
        {"PointColorArray", "other-lines"},
    }, true);
    auto* doc = openDocument(path);
    ASSERT_NE(doc, nullptr);
    doc->removeObject("OtherBox");

    const auto outcome = doc->saveWithOutcome();
    ASSERT_TRUE(outcome.succeeded());
    ASSERT_FALSE(outcome.warnings.empty());
    EXPECT_TRUE(contains(outcome.warnings.front(), "no Count attribute"));
    EXPECT_FALSE(hasArchiveEntry(path, "GuiDocument.xml"));
}

TEST_F(DocumentGuiPreservationTest, warnsWhenDeletedObjectCountAttributeIsUnterminated)
{
    const std::string colorBody = colorProviderBody("ShapeAppearance", "LineColorArray");
    const std::string otherBody = colorProviderBody("ShapeAppearance1", "PointColorArray");
    std::string guiXml = makeGuiDocument({
        {"ColorBox", colorBody},
        {"OtherBox", otherBody},
    });
    const auto countPos = guiXml.find("Count=\"2\"");
    ASSERT_NE(countPos, std::string::npos);
    guiXml.replace(countPos, std::string("Count=\"2\"").size(), "Count=\"2");
    createSourceDocument({
        {"GuiDocument.xml", guiXml},
        {"ShapeAppearance", "colors"},
        {"LineColorArray", "lines"},
        {"ShapeAppearance1", "other-colors"},
        {"PointColorArray", "other-lines"},
    }, true);
    auto* doc = openDocument(path);
    ASSERT_NE(doc, nullptr);
    doc->removeObject("OtherBox");

    const auto outcome = doc->saveWithOutcome();
    ASSERT_TRUE(outcome.succeeded());
    ASSERT_FALSE(outcome.warnings.empty());
    EXPECT_TRUE(contains(outcome.warnings.front(), "unterminated ViewProviderData Count attribute"));
    EXPECT_FALSE(hasArchiveEntry(path, "GuiDocument.xml"));
}

TEST_F(DocumentGuiPreservationTest, preservesMinimalGuiDocumentWithoutViewProviderData)
{
    const std::string guiXml =
        "<?xml version='1.0' encoding='utf-8'?>\n"
        "<Document SchemaVersion=\"1\"><Camera settings=\"\"/></Document>\n";
    createSourceDocument({{"GuiDocument.xml", guiXml}});
    auto* doc = openDocument(path);
    ASSERT_NE(doc, nullptr);
    auto* box = dynamic_cast<App::FeatureTest*>(doc->getObject("ColorBox"));
    ASSERT_NE(box, nullptr);
    box->Integer.setValue(32);

    const auto outcome = doc->saveWithOutcome();
    ASSERT_TRUE(outcome.succeeded());
    EXPECT_TRUE(outcome.warnings.empty());
    EXPECT_EQ(readArchiveEntry(path, "GuiDocument.xml"), guiXml);
}

TEST_F(DocumentGuiPreservationTest, sourceWithoutGuiDocumentSavesWithoutWarning)
{
    createSourceDocument({});
    auto* doc = openDocument(path);
    ASSERT_NE(doc, nullptr);
    auto* box = dynamic_cast<App::FeatureTest*>(doc->getObject("ColorBox"));
    ASSERT_NE(box, nullptr);
    box->Integer.setValue(33);

    const auto outcome = doc->saveWithOutcome();
    ASSERT_TRUE(outcome.succeeded());
    EXPECT_TRUE(outcome.warnings.empty());
    EXPECT_FALSE(hasArchiveEntry(path, "GuiDocument.xml"));
}

TEST_F(DocumentGuiPreservationTest, registeredGuiDocumentSubscriberWinsOverPreservedCopy)
{
    const std::string guiXml = makeGuiDocument(
        {{"ColorBox", colorProviderBody("ShapeAppearance", "LineColorArray")}});
    createSourceDocument({
        {"GuiDocument.xml", guiXml},
        {"ShapeAppearance", "colors"},
        {"LineColorArray", "lines"},
    });
    auto* doc = openDocument(path);
    ASSERT_NE(doc, nullptr);
    auto* box = dynamic_cast<App::FeatureTest*>(doc->getObject("ColorBox"));
    ASSERT_NE(box, nullptr);
    box->Integer.setValue(44);

    const std::string replacementXml = "<Document SchemaVersion=\"1\"/>\n";
    ReplacementGuiDocument replacement(replacementXml);
    auto connection = doc->signalSaveDocument.connect(
        [&](Base::Writer& writer) {
            writer.addFile("GuiDocument.xml", &replacement);
        }
    );
    const auto outcome = doc->saveWithOutcome();
    connection.disconnect();

    ASSERT_TRUE(outcome.succeeded());
    EXPECT_TRUE(outcome.warnings.empty());
    EXPECT_EQ(readArchiveEntry(path, "GuiDocument.xml"), replacementXml);
    EXPECT_FALSE(hasArchiveEntry(path, "ShapeAppearance"));
    EXPECT_FALSE(hasArchiveEntry(path, "LineColorArray"));
}
