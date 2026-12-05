// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <Base/Factory.h>

namespace
{

// Counts live producers, so a test can see which ones the factory deleted.
class CountingProducer: public Base::AbstractProducer
{
public:
    explicit CountingProducer(int& alive, int value)
        : alive(alive)
        , value(value)
    {
        ++alive;
    }
    ~CountingProducer() override
    {
        --alive;
    }
    void* Produce() const override
    {
        return new int(value);
    }

    FC_DISABLE_COPY_MOVE(CountingProducer)

private:
    int& alive;
    int value;
};

class TestFactory: public Base::Factory
{
public:
    TestFactory() = default;
    int produce(const char* name) const
    {
        auto* made = static_cast<int*>(Produce(name));
        int result = made ? *made : -1;
        delete made;
        return result;
    }
};

}  // namespace

TEST(Factory, replacingAProducerDeletesTheOldOne)
{
    int alive = 0;
    {
        TestFactory factory;
        factory.AddProducer("Item", new CountingProducer(alive, 1));
        factory.AddProducer("Item", new CountingProducer(alive, 2));
        // The first producer is unreachable once replaced, so the factory frees it.
        EXPECT_EQ(alive, 1);
        EXPECT_EQ(factory.produce("Item"), 2);
    }
    EXPECT_EQ(alive, 0);
}

TEST(Factory, registeringTheSameProducerAgainKeepsIt)
{
    int alive = 0;
    {
        TestFactory factory;
        auto* producer = new CountingProducer(alive, 3);
        factory.AddProducer("Item", producer);
        factory.AddProducer("Item", producer);
        EXPECT_EQ(alive, 1);
        EXPECT_EQ(factory.produce("Item"), 3);
    }
    EXPECT_EQ(alive, 0);
}
