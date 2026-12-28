// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <Mod/Part/App/TopoShape.h>
#include <Mod/Part/App/TopoShapeCache.h>

#include <src/App/InitApplication.h>
#include <gp_Quaternion.hxx>
#include <TopoDS_TVertex.hxx>
#include <BRep_TVertex.hxx>
#include <BRep_Builder.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <TopoDS_Edge.hxx>

#include <array>
#include <atomic>
#include <barrier>
#include <string>
#include <thread>
#include <vector>

// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)

class ShapeRelationKey: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }
};

TEST_F(ShapeRelationKey, HistoryTraceTypeComparison)
{
    // Arrange
    Data::MappedName mappedName {"mappedName"};
    Part::HistoryTraceType htt1 {Part::HistoryTraceType::stopOnTypeChange};
    Part::HistoryTraceType htt2 {Part::HistoryTraceType::followTypeChange};
    Part::ShapeRelationKey key1 {mappedName, htt1};
    Part::ShapeRelationKey key2 {mappedName, htt2};

    // Act
    bool key1LessThanKey2 = key1 < key2;

    // Assert
    ASSERT_TRUE(key1LessThanKey2);
}

class TopoShapeCacheTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _docName = App::GetApplication().getUniqueDocumentName("test");
        App::GetApplication().newDocument(_docName.c_str(), "testUser");
        _sids = &_sid;
        _hasher = Base::Reference<App::StringHasher>(new App::StringHasher);
        ASSERT_EQ(_hasher.getRefCount(), 1);
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(_docName.c_str());
    }

private:
    std::string _docName;
    Data::ElementIDRefs _sid;
    QVector<App::StringIDRef>* _sids = nullptr;
    App::StringHasherRef _hasher;
};

TEST_F(TopoShapeCacheTest, ConstructionFromTopoDS_Shape)
{
    // Arrange - create a TopoDS shape with some location transformation applied
    TopoDS_Vertex vertex;
    gp_Quaternion quaternion(1.0, 2.0, 3.0, 4.0);
    gp_Trsf transform;
    transform.SetRotation(quaternion);
    auto location = TopLoc_Location(transform);
    vertex.Location(location);

    // Act
    auto cache = Part::TopoShapeCache(vertex);

    // Assert - ensure the location of the cached shape was zeroed out
    EXPECT_NE(cache.shape.Location(), vertex.Location());
}

TEST_F(TopoShapeCacheTest, InsertRelationIntoEmptyTableCompacts)
{
    // Arrange
    Data::IndexedName indexedName {"EDGE1"};
    auto mappedName = Data::MappedName::fromRawData("#94;:G0;XTR;:H19:8,F;:H1a,F;BND:-1:0;:H1b:10,F");
    ASSERT_TRUE(mappedName.isRaw());
    Data::MappedElement mappedElement1 {indexedName, mappedName};
    QVector<Data::MappedElement> vectorOfElements {mappedElement1};
    TopoDS_Vertex vertex;
    Part::TopoShapeCache cache(vertex);
    Part::ShapeRelationKey key {mappedName, Part::HistoryTraceType::followTypeChange};

    // Act
    cache.insertRelation(key, vectorOfElements);

    // Assert
    auto foundIterator = cache.relations.find(key);
    EXPECT_NE(foundIterator, cache.relations.end());
    EXPECT_FALSE(foundIterator->first.name.isRaw());  // compact() was called
}

TEST_F(TopoShapeCacheTest, InsertAlreadyExistsUpdatesExisting)
{
    // Arrange
    Data::IndexedName indexedName {"EDGE1"};
    Data::MappedName mappedName("#94;:G0;XTR;:H19:8,F;:H1a,F;BND:-1:0;:H1b:10,F");
    Data::MappedElement mappedElement1 {indexedName, mappedName};
    QVector<Data::MappedElement> vectorOfElements {mappedElement1};
    TopoDS_Vertex vertex;
    Part::TopoShapeCache cache(vertex);
    Part::ShapeRelationKey key {mappedName, Part::HistoryTraceType::followTypeChange};

    // Act
    cache.insertRelation(key, vectorOfElements);
    QVector<Data::MappedElement> emptyVector;
    cache.insertRelation(key, emptyVector);

    // Assert
    EXPECT_TRUE(cache.relations.find(key)->second.empty());
}

TEST_F(TopoShapeCacheTest, IsTouchedNotPartners)
{
    // Arrange
    BRep_TVertex* vertex1 = new BRep_TVertex;
    vertex1->Pnt(gp_Pnt(1.0, 1.0, 1.0));
    BRep_TVertex* vertex2 = new BRep_TVertex;
    vertex2->Pnt(gp_Pnt(2.0, 2.0, 2.0));
    opencascade::handle<TopoDS_TShape> handle1(vertex1);
    opencascade::handle<TopoDS_TShape> handle2(vertex2);
    TopoDS_Vertex tds1;
    TopoDS_Vertex tds2;
    tds1.TShape(handle1);
    tds2.TShape(handle2);
    ASSERT_FALSE(tds1.IsPartner(tds2));
    Part::TopoShapeCache cache(tds1);

    // Act & Assert
    EXPECT_TRUE(cache.isTouched(tds2));
}

TEST_F(TopoShapeCacheTest, IsTouchedArePartners)
{
    // Arrange
    BRep_TVertex* vertex1 = new BRep_TVertex;
    vertex1->Pnt(gp_Pnt(1.0, 1.0, 1.0));
    opencascade::handle<TopoDS_TShape> handle1(vertex1);
    TopoDS_Vertex tds1;
    TopoDS_Vertex tds2;
    tds1.TShape(handle1);
    tds2.TShape(handle1);
    ASSERT_TRUE(tds1.IsPartner(tds2));
    Part::TopoShapeCache cache(tds1);

    // Act & Assert
    EXPECT_FALSE(cache.isTouched(tds2));
}

std::tuple<TopoDS_Shape, std::pair<TopoDS_Shape, TopoDS_Shape>> CreateShapeWithSubshapes()
{
    auto edge1 = BRepBuilderAPI_MakeEdge(gp_Pnt(0.0, 0.0, 0.0), gp_Pnt(1.0, 0.0, 0.0)).Edge();
    auto edge2 = BRepBuilderAPI_MakeEdge(gp_Pnt(1.0, 0.0, 0.0), gp_Pnt(2.0, 0.0, 0.0)).Edge();
    auto fuse = BRepAlgoAPI_Fuse(edge1, edge2);
    fuse.Build();
    return {fuse.Shape(), {edge1, edge2}};
}

TEST_F(TopoShapeCacheTest, GetAncestrySHAPE)
{
    // Arrange
    auto shape = std::get<0>(CreateShapeWithSubshapes());
    Part::TopoShapeCache cache(shape);

    // Act
    auto ancestry = cache.getAncestry(TopAbs_SHAPE);

    // Assert
    EXPECT_EQ(2, ancestry.count());
}

TEST_F(TopoShapeCacheTest, GetAncestryEDGE)
{
    // Arrange
    auto shape = std::get<0>(CreateShapeWithSubshapes());
    Part::TopoShapeCache cache(shape);

    // Act
    auto ancestry = cache.getAncestry(TopAbs_EDGE);

    // Assert
    EXPECT_EQ(2, ancestry.count());
}

TEST_F(TopoShapeCacheTest, GetAncestryFACE)
{
    // Arrange
    auto shape = std::get<0>(CreateShapeWithSubshapes());
    Part::TopoShapeCache cache(shape);

    // Act
    auto ancestry = cache.getAncestry(TopAbs_FACE);

    // Assert
    EXPECT_EQ(0, ancestry.count());
}

TEST_F(TopoShapeCacheTest, CountShape)
{
    // Arrange
    auto shape = std::get<0>(CreateShapeWithSubshapes());
    Part::TopoShapeCache cache(shape);

    // Act
    int countOfEdges = cache.countShape(TopAbs_EDGE);
    int countOfFaces = cache.countShape(TopAbs_FACE);
    int countOfShapes = cache.countShape(TopAbs_SHAPE);

    // Assert
    EXPECT_EQ(2, countOfEdges);
    EXPECT_EQ(0, countOfFaces);
    EXPECT_EQ(2, countOfShapes);
}

TEST_F(TopoShapeCacheTest, FindShapeGivenSubshape)
{
    // Arrange
    const auto [shape, ancestors] = CreateShapeWithSubshapes();
    Part::TopoShapeCache cache(shape);

    // Act
    auto shapeResult1 = cache.findShape(ancestors.first, shape);
    auto shapeResult2 = cache.findShape(ancestors.second, shape);

    // Assert
    EXPECT_NE(0, shapeResult1);
    EXPECT_NE(0, shapeResult2);
}

TEST_F(TopoShapeCacheTest, FindShapeGivenTypeAndIndex)
{
    // Arrange
    const auto [shape, ancestors] = CreateShapeWithSubshapes();
    Part::TopoShapeCache cache(shape);

    // Act
    auto shapeResult = cache.findShape(ancestors.first, TopAbs_EDGE, 1);  // NOT zero-indexed!

    // Assert
    EXPECT_FALSE(shapeResult.IsNull());
}

std::tuple<TopoDS_Shape, std::pair<TopoDS_Shape, TopoDS_Shape>> CreateFusedCubes()
{
    auto boxMaker1 = BRepPrimAPI_MakeBox(1.0, 1.0, 1.0);
    boxMaker1.Build();
    auto box1 = boxMaker1.Shape();

    auto boxMaker2 = BRepPrimAPI_MakeBox(1.0, 1.0, 1.0);
    boxMaker2.Build();
    auto box2 = boxMaker2.Shape();
    auto transform = gp_Trsf();
    transform.SetTranslation(gp_Pnt(0.0, 0.0, 0.0), gp_Pnt(1.0, 0.0, 0.0));
    box2.Location(TopLoc_Location(transform));

    auto fuse = BRepAlgoAPI_Fuse(box1, box2);
    fuse.Build();

    return {fuse, {box1, box2}};
}

TEST_F(TopoShapeCacheTest, FindAncestor)
{
    // Arrange
    const auto [shape, ancestors] = CreateFusedCubes();
    Part::TopoShapeCache cache(shape);

    // Act
    auto ancestorResultCompound = cache.findAncestor(ancestors.first, shape, TopAbs_COMPOUND);

    // Assert
    EXPECT_FALSE(ancestorResultCompound.IsNull());
}

TEST(TopoShapeCacheConcurrencyTest, SubshapeMapInitializationReturnsCompleteMaps)
{
    BRep_Builder builder;
    TopoDS_Compound compound;
    builder.MakeCompound(compound);
    constexpr int boxCount = 128;
    for (int i = 0; i < boxCount; ++i) {
        builder.Add(compound, BRepPrimAPI_MakeBox(1.0, 1.0, 1.0).Shape());
    }

    constexpr int workers = 4;
    for (int attempt = 0; attempt < 8; ++attempt) {
        Part::TopoShapeCache cache(compound);
        std::barrier start(workers);
        std::array<int, workers> counts {};
        std::vector<std::jthread> threads;
        for (int worker = 0; worker < workers; ++worker) {
            threads.emplace_back([&, worker] {
                start.arrive_and_wait();
                counts[worker] = cache.countShape(TopAbs_EDGE);
            });
        }
        threads.clear();  // Join before inspecting results or destroying the cache.
        for (const int count : counts) {
            EXPECT_EQ(count, boxCount * 12);
        }
    }
}

TEST(TopoShapeCacheConcurrencyTest, AncestorMapInitializationFindsEveryAncestor)
{
    BRep_Builder builder;
    TopoDS_Compound compound;
    builder.MakeCompound(compound);
    TopoDS_Shape edge;
    for (int i = 0; i < 128; ++i) {
        const auto box = BRepPrimAPI_MakeBox(1.0, 1.0, 1.0).Shape();
        builder.Add(compound, box);
        edge = TopExp_Explorer(box, TopAbs_EDGE).Current();
    }

    constexpr int workers = 4;
    for (int attempt = 0; attempt < 8; ++attempt) {
        Part::TopoShapeCache cache(compound);
        // Isolate initialization of the edge-to-face map from the face map.
        cache.getAncestry(TopAbs_FACE);
        std::barrier start(workers);
        std::array<std::vector<TopoDS_Shape>, workers> ancestors;
        std::vector<std::jthread> threads;
        for (int worker = 0; worker < workers; ++worker) {
            threads.emplace_back([&, worker] {
                start.arrive_and_wait();
                cache.findAncestor(compound, edge, TopAbs_FACE, &ancestors[worker]);
            });
        }
        threads.clear();
        for (const auto& faces : ancestors) {
            ASSERT_EQ(faces.size(), 2);
            for (const auto& face : faces) {
                EXPECT_EQ(face.ShapeType(), TopAbs_FACE);
                EXPECT_GT(Part::TopoShapeCache(face).findShape(face, edge), 0);
            }
        }
    }
}

TEST_F(TopoShapeCacheTest, CanMapElementClearsRelationsSharedByCopies)
{
    const auto shape = BRepPrimAPI_MakeBox(1.0, 1.0, 1.0).Shape();
    Part::TopoShape source(shape, 1);
    source.initCache();
    Part::TopoShape copy(source);
    Part::TopoShape other(shape, 2);
    const Data::MappedName key("Relation");
    const auto trace = Part::HistoryTraceType::followTypeChange;
    const QVector<Data::MappedElement> relation {
        {Data::IndexedName("Edge", 1), Data::MappedName("Related")},
    };
    QVector<Data::MappedElement> found;

    EXPECT_FALSE(source.getRelatedElementsCached(key, trace, found));
    source.cacheRelatedElements(key, trace, relation);
    ASSERT_TRUE(copy.getRelatedElementsCached(key, trace, found));
    EXPECT_EQ(found, relation);

    ASSERT_TRUE(source.canMapElement(other));

    EXPECT_FALSE(copy.getRelatedElementsCached(key, trace, found));
}

TEST_F(TopoShapeCacheTest, ConcurrentCopiesInsertAndLookUpRelations)
{
    const auto shape = BRepPrimAPI_MakeBox(1.0, 1.0, 1.0).Shape();
    constexpr int workers = 4;
    constexpr int keysPerWorker = 512;
    constexpr int attempts = 8;
    const auto trace = Part::HistoryTraceType::followTypeChange;
    constexpr int totalKeys = workers * keysPerWorker;
    std::vector<Data::MappedName> keys;
    std::vector<QVector<Data::MappedElement>> values;
    keys.reserve(totalKeys);
    values.reserve(totalKeys);
    for (int i = 0; i < totalKeys; ++i) {
        keys.emplace_back("Relation" + std::to_string(i));
        values.push_back(
            {Data::MappedElement(Data::IndexedName("Edge", i % 12 + 1), keys.back())}
        );
    }

    for (int attempt = 0; attempt < attempts; ++attempt) {
        Part::TopoShape source(shape, 1);
        source.initCache();
        std::vector<Part::TopoShape> copies;
        copies.reserve(workers);
        for (int worker = 0; worker < workers; ++worker) {
            copies.emplace_back(source);
        }

        std::barrier start(workers);
        std::atomic<int> failures {0};
        std::vector<std::jthread> threads;
        threads.reserve(workers);
        for (int worker = 0; worker < workers; ++worker) {
            threads.emplace_back([&, worker] {
                start.arrive_and_wait();
                for (int i = 0; i < keysPerWorker; ++i) {
                    const int index = worker * keysPerWorker + i;
                    copies[worker].cacheRelatedElements(keys[index], trace, values[index]);
                    QVector<Data::MappedElement> found;
                    if (!copies[(worker + 1) % workers].getRelatedElementsCached(
                            keys[index],
                            trace,
                            found
                        )
                        || found != values[index]) {
                        ++failures;
                    }
                }
            });
        }
        threads.clear();  // Join before inspecting results or destroying the cache.

        ASSERT_EQ(failures.load(), 0);
        for (int i = 0; i < totalKeys; ++i) {
            QVector<Data::MappedElement> found;
            ASSERT_TRUE(source.getRelatedElementsCached(keys[i], trace, found))
                << "relation " << i << " missing after concurrent insert";
            ASSERT_EQ(found, values[i]);
        }
    }
}

TEST_F(TopoShapeCacheTest, ConcurrentReadersInitializeOneCache)
{
    const auto shapeData = BRepPrimAPI_MakeBox(1.0, 1.0, 1.0).Shape();
    constexpr int workers = 8;
    constexpr int rounds = 64;
    for (int round = 0; round < rounds; ++round) {
        Part::TopoShape uncached(shapeData, 1);
        QVector<Data::MappedElement> found;
        EXPECT_FALSE(
            uncached.getRelatedElementsCached(
                Data::MappedName("Relation"),
                Part::HistoryTraceType::followTypeChange,
                found
            )
        );
        std::barrier start(workers);
        std::array<std::size_t, workers> faceCounts {};
        std::vector<std::jthread> threads;
        threads.reserve(workers);
        for (int worker = 0; worker < workers; ++worker) {
            threads.emplace_back([&, worker] {
                start.arrive_and_wait();
                faceCounts[worker] = uncached.getSubTopoShapes(TopAbs_FACE).size();
            });
        }
        threads.clear();
        for (const auto count : faceCounts) {
            ASSERT_EQ(count, 6);
        }
    }
}

TEST_F(TopoShapeCacheTest, ConcurrentReadersReplaceOutdatedCacheOnce)
{
    const auto shapeData = BRepPrimAPI_MakeBox(1.0, 1.0, 1.0).Shape();
    constexpr int workers = 8;
    constexpr int rounds = 64;
    const auto elementMap = std::make_shared<Data::ElementMap>();
    const std::vector<Data::ElementMapPtr> spareOwners(workers * rounds * 2, elementMap);
    for (int round = 0; round < rounds; ++round) {
        Part::TopoShape shape(shapeData, 1);
        shape.resetElementMap(elementMap);
        // Make the existing cache outdated without refreshing it.
        const_cast<TopoDS_Shape&>(shape.getShape()).Reverse();
        const auto ownersBefore = elementMap.use_count();
        std::barrier start(workers);
        std::array<std::size_t, workers> faceCounts {};
        std::vector<std::jthread> threads;
        threads.reserve(workers);
        for (int worker = 0; worker < workers; ++worker) {
            threads.emplace_back([&, worker] {
                start.arrive_and_wait();
                faceCounts[worker] = shape.getSubTopoShapes(TopAbs_FACE).size();
            });
        }
        threads.clear();
        for (const auto count : faceCounts) {
            ASSERT_EQ(count, 6);
        }
        // The replaced cache held one owner of the element map and is released once.
        EXPECT_EQ(elementMap.use_count(), ownersBefore - 1);
    }
}

TEST_F(TopoShapeCacheTest, ConcurrentCopiesReplaceTheSharedElementMapOnce)
{
    Part::TopoShape source(BRepPrimAPI_MakeBox(1.0, 1.0, 1.0).Shape());
    const auto first = std::make_shared<Data::ElementMap>();
    const auto second = std::make_shared<Data::ElementMap>();
    source.resetElementMap(first);

    // Every copy of the source stores the first map in the cache that all copies share;
    // giving a copy its own map stores the second one there.
    const auto replaceSharedMap = [&] {
        Part::TopoShape copy(source);
        copy.resetElementMap(second);
    };
    replaceSharedMap();

    // The spare owners keep both maps alive should the cache release them too often.
    constexpr int workers = 4;
    constexpr int rounds = 2000;
    const std::vector<Data::ElementMapPtr> spareFirst(workers * rounds * 2, first);
    const std::vector<Data::ElementMapPtr> spareSecond(workers * rounds * 2, second);
    const auto firstOwners = first.use_count();
    const auto secondOwners = second.use_count();

    std::barrier start(workers);
    std::vector<std::jthread> threads;
    for (int worker = 0; worker < workers; ++worker) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            for (int round = 0; round < rounds; ++round) {
                replaceSharedMap();
            }
        });
    }
    threads.clear();  // Join before counting the owners.
    replaceSharedMap();

    EXPECT_EQ(first.use_count(), firstOwners);
    EXPECT_EQ(second.use_count(), secondOwners);
}

// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers)
