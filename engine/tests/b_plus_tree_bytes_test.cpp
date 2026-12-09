// Byte-string keys (M5): trees whose keys are not int64.
//
// The int64 tests (insert/delete/search/concurrency/recovery) already run on
// the byte-key code underneath; these tests use key sizes other than 8 and
// keys full of 0x00 and 0xFF bytes, which int64 keys rarely produce.

#include <gtest/gtest.h>

#include <unistd.h>

#include <cstdio>
#include <map>
#include <random>
#include <stdexcept>
#include <string>

#include "minidb/b_plus_tree.h"
#include "minidb/database.h"
#include "minidb/disk_manager.h"

namespace minidb {
namespace {

class BPlusTreeBytesTest : public ::testing::Test {
protected:
    void SetUp() override {
        prefix_ = "bptree_bytes_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        Cleanup();
    }
    void TearDown() override { Cleanup(); }
    void Cleanup() {
        for (const char* ext : {".db", ".wal", ".master", ".master.tmp"}) {
            std::remove((prefix_ + ext).c_str());
        }
    }

    std::map<std::string, ValueType> ReadAll(const BPlusTree& tree) {
        std::map<std::string, ValueType> out;
        for (auto it = tree.Begin(); it.Valid(); it.Next()) {
            out.emplace(std::string(it.KeyBytes()), it.Value());
        }
        return out;
    }

    std::string prefix_;
};


// Random keys drawn from a small alphabet that includes 0x00 and 0xFF, so
// many keys share long prefixes and differ only in their last bytes.
std::string RandomKey(std::mt19937_64& rng, int size) {
    static const char kAlphabet[] = {'\x00', '\x01', 'a', 'b', '\x7f', '\x80', '\xfe', '\xff'};
    std::string key(static_cast<std::size_t>(size), '\0');
    for (char& c : key) {
        c = kAlphabet[rng() % sizeof(kAlphabet)];
    }
    return key;
}


// Thousands of random inserts and removes on a tree with 24-byte keys and
// tiny nodes (many splits, borrows and merges), checked against std::map:
// same contents, same order (std::string compares bytes as unsigned, like
// memcmp), and every B+ tree invariant after every 200 operations.
TEST_F(BPlusTreeBytesTest, RandomOpsWithLongKeysMatchStdMap) {
    DiskManager dm(prefix_ + ".db");
    BufferPoolManager bpm(32, &dm);
    BPlusTree tree(&bpm, kInvalidPageId, 4, 4, nullptr, 24);
    ASSERT_EQ(tree.KeySize(), 24);

    std::mt19937_64 rng(7);
    std::map<std::string, ValueType> expected;
    for (int op = 0; op < 6000; ++op) {
        // Short random prefix, so keys collide often enough to test duplicates.
        std::string key = RandomKey(rng, 3) + std::string(21, 'x');
        if (rng() % 3 != 0) {
            ValueType v = static_cast<ValueType>(rng() % 1000);
            bool inserted = tree.Insert(key, v);
            EXPECT_EQ(inserted, expected.emplace(key, v).second);
        } else {
            ValueType removed = -1;
            bool was_there = expected.count(key) > 0;
            EXPECT_EQ(tree.Remove(key, nullptr, &removed), was_there);
            if (was_there) {
                EXPECT_EQ(removed, expected[key]);
                expected.erase(key);
            }
        }
        if (op % 200 == 0) {
            ASSERT_EQ(tree.CheckIntegrity(), "") << "after op " << op;
        }
    }
    EXPECT_EQ(tree.CheckIntegrity(), "");
    EXPECT_EQ(ReadAll(tree), expected);
    for (const auto& [k, v] : expected) {
        EXPECT_EQ(tree.Find(k), v);
    }
}


// Begin(lo) starts at the first key >= lo in byte order, and a scan runs to
// the very largest possible key (all 0xFF) and stops there.
TEST_F(BPlusTreeBytesTest, ScanOrderAndEdgesOfTheKeySpace) {
    DiskManager dm(prefix_ + ".db");
    BufferPoolManager bpm(16, &dm);
    BPlusTree tree(&bpm, kInvalidPageId, 3, 3, nullptr, 2);

    std::string keys[] = {std::string("\x00\x00", 2), std::string("\x00\xff", 2), std::string("\x01\x00", 2),
                          std::string("\x7f\xff", 2), std::string("\x80\x00", 2), std::string("\xff\xff", 2)};
    for (int i = 5; i >= 0; --i) {
        ASSERT_TRUE(tree.Insert(keys[i], i));
    }

    std::vector<ValueType> order;
    for (auto it = tree.Begin(); it.Valid(); it.Next()) {
        order.push_back(it.Value());
    }
    EXPECT_EQ(order, (std::vector<ValueType>{0, 1, 2, 3, 4, 5}));

    auto it = tree.Begin(std::string("\x00\x01", 2));   // between keys 0 and 1
    ASSERT_TRUE(it.Valid());
    EXPECT_EQ(it.Value(), 1);

    it = tree.Begin(std::string("\xff\xff", 2));
    ASSERT_TRUE(it.Valid());
    EXPECT_EQ(it.Value(), 5);
    it.Next();
    EXPECT_FALSE(it.Valid());
}


// A key of the wrong size is a programming error: memcmp would read past a
// short key or ignore the tail of a long one.
TEST_F(BPlusTreeBytesTest, WrongKeySizeIsRejected) {
    DiskManager dm(prefix_ + ".db");
    BufferPoolManager bpm(8, &dm);
    BPlusTree tree(&bpm, kInvalidPageId, 0, 0, nullptr, 16);
    EXPECT_THROW(tree.Insert(std::string(15, 'a'), 1), std::invalid_argument);
    EXPECT_THROW(tree.Find(std::string(17, 'a')), std::invalid_argument);
    EXPECT_THROW(BPlusTree(&bpm, kInvalidPageId, 0, 0, nullptr, kMaxKeySize + 1), std::invalid_argument);
    // 0 = as many as fit in a page for this key size.
    EXPECT_EQ(tree.LeafMaxSize(), LeafCapacity(16));
}


// Rollback undoes finished operations logically, from OP_END records that
// now carry the key bytes. Long keys, many splits and merges, then abort:
// the tree must be exactly as it was, including after a reopen (the tree's
// key size comes from its header page).
TEST_F(BPlusTreeBytesTest, AbortWithLongKeysRestoresTheTree) {
    auto key_of = [](int i) {
        std::string k = std::to_string(1000000 + i);   // fixed width, sorts like i
        return k + std::string(40 - k.size(), '\xff');
    };
    page_id_t header;
    std::map<std::string, ValueType> before;
    {
        Database db(prefix_);
        Transaction* t = db.Begin();
        BPlusTree tree(db.Bpm(), kInvalidPageId, 5, 5, t, 40);
        header = tree.HeaderPageId();
        for (int i = 0; i < 200; ++i) {
            tree.Insert(key_of(i), i, t);
        }
        db.Commit(t);
        before = ReadAll(tree);

        Transaction* loser = db.Begin();
        for (int i = 0; i < 200; i += 2) tree.Remove(key_of(i), loser);    // merges
        for (int i = 200; i < 400; ++i) tree.Insert(key_of(i), i, loser);  // splits
        db.Abort(loser);

        EXPECT_EQ(tree.CheckIntegrity(), "");
        EXPECT_EQ(ReadAll(tree), before);
    }
    Database db(prefix_);
    BPlusTree tree(db.Bpm(), header);
    EXPECT_EQ(tree.KeySize(), 40);
    EXPECT_EQ(ReadAll(tree), before);
}

}  // namespace
}  // namespace minidb
