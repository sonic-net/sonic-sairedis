#include "OidRefCounter.h"

#include <gtest/gtest.h>

#include <memory>

using namespace saimeta;

TEST(OidRefCounter, objectReferenceIncrement)
{
    OidRefCounter c;

    EXPECT_THROW(c.objectReferenceIncrement(1), std::runtime_error);
}

TEST(OidRefCounter, bulkIncrementsAreIndependentPerCounter)
{
    OidRefCounter first;
    OidRefCounter second;
    first.objectReferenceInsert(1);
    second.objectReferenceInsert(1);

    first.startBulkReferenceIncrements();
    first.objectReferenceIncrement(1);
    second.flushBulkReferenceIncrements();
    EXPECT_EQ(first.getObjectReferenceCount(1), 0);

    second.startBulkReferenceIncrements();
    second.objectReferenceIncrement(1);
    first.objectReferenceIncrement(1);
    first.flushBulkReferenceIncrements();
    EXPECT_EQ(first.getObjectReferenceCount(1), 2);
    EXPECT_EQ(second.getObjectReferenceCount(1), 0);

    second.flushBulkReferenceIncrements();
    EXPECT_EQ(second.getObjectReferenceCount(1), 1);
}

TEST(OidRefCounter, bulkIncrementsBeyondBatchCapacity)
{
    OidRefCounter counter;
    counter.startBulkReferenceIncrements();
    for (sai_object_id_t oid = 1; oid <= 9; ++oid)
    {
        counter.objectReferenceInsert(oid);
        counter.objectReferenceIncrement(oid);
        counter.objectReferenceIncrement(oid);
    }

    EXPECT_EQ(counter.getObjectReferenceCount(1), 0);
    EXPECT_EQ(counter.getObjectReferenceCount(9), 2);
    EXPECT_THROW(counter.objectReferenceIncrement(10), std::runtime_error);
    counter.flushBulkReferenceIncrements();

    for (sai_object_id_t oid = 1; oid <= 9; ++oid)
    {
        EXPECT_EQ(counter.getObjectReferenceCount(oid), 2);
    }
}

TEST(OidRefCounter, bulkIncrementsRespectRemovalAndClear)
{
    OidRefCounter counter;
    counter.objectReferenceInsert(1);
    counter.startBulkReferenceIncrements();
    counter.objectReferenceIncrement(1);
    EXPECT_THROW(counter.objectReferenceRemove(1), std::runtime_error);

    counter.startBulkReferenceIncrements();
    counter.objectReferenceIncrement(1);
    counter.objectReferenceDecrement(1);
    counter.flushBulkReferenceIncrements();
    EXPECT_EQ(counter.getObjectReferenceCount(1), 1);

    counter.startBulkReferenceIncrements();
    counter.objectReferenceIncrement(1);
    counter.clear();
    counter.objectReferenceInsert(1);
    counter.flushBulkReferenceIncrements();
    EXPECT_EQ(counter.getObjectReferenceCount(1), 0);
}

TEST(OidRefCounter, objectReferenceDecrement)
{
    OidRefCounter c;

    EXPECT_THROW(c.objectReferenceDecrement(1), std::runtime_error);

    c.objectReferenceInsert(2);

    EXPECT_THROW(c.objectReferenceDecrement(2), std::runtime_error);
}

TEST(OidRefCounter, objectReferenceDecrement_list)
{
    OidRefCounter c;

    sai_object_list_t list;

    sai_object_id_t l[2] = {1, 2};

    list.count = 2;
    list.list = l;

    EXPECT_THROW(c.objectReferenceDecrement(list), std::runtime_error);
}

TEST(OidRefCounter, objectReferenceInsert)
{
    OidRefCounter c;

    c.objectReferenceInsert(2);

    EXPECT_THROW(c.objectReferenceInsert(2), std::runtime_error);
}

TEST(OidRefCounter, objectReferenceRemove)
{
    OidRefCounter c;

    c.objectReferenceInsert(2);

    c.objectReferenceIncrement(2);

    EXPECT_THROW(c.objectReferenceRemove(2), std::runtime_error);

    EXPECT_THROW(c.objectReferenceRemove(3), std::runtime_error);
}

TEST(OidRefCounter, getObjectReferenceCount)
{
    OidRefCounter c;

    EXPECT_THROW(c.getObjectReferenceCount(3), std::runtime_error);
}


TEST(OidRefCounter, isObjectInUse)
{
    OidRefCounter c;

    EXPECT_THROW(c.isObjectInUse(3), std::runtime_error);
}

TEST(OidRefCounter, getAllReferences)
{
    OidRefCounter c;

    EXPECT_EQ(c.getAllReferences().size(), 0);
}

TEST(OidRefCounter, objectReferenceClear)
{
    OidRefCounter c;

    EXPECT_THROW(c.objectReferenceClear(2), std::runtime_error);
}
