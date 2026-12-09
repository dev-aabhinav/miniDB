#include "minidb/b_plus_tree.h"

#include <gtest/gtest.h>

#include <limits>

#include <algorithm>
#include <cstdio>
#include <random>
#include <set>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#include "minidb/page_guard.h"

namespace minidb {
namespace {

// ---------------------------------------------------------------
// Node-level tests (no buffer pool needed)
// ---------------------------------------------------------------

TEST(BPlusTreeNodeTest, CapacitiesMatchTheMath) {
    EXPECT_EQ(kLeafCapacity, 254);       // 24 + 254 * (8 + 8) = 4088 (255 would be 4104)
    EXPECT_EQ(kInternalCapacity, 339);   // 24 + 339 * (8 + 4) = 4092 (340 would be 4104)
    EXPECT_EQ(LeafCapacity(32), 101);    // 24 + 101 * 40 = 4064 (102 would be 4104)
    EXPECT_EQ(LeafCapacity(kMaxKeySize), 15);
    EXPECT_EQ(InternalCapacity(kMaxKeySize), 15);
}


// The order of encoded int64 keys under memcmp is numeric order, including
// across zero and at the extremes.
TEST(BPlusTreeNodeTest, Int64KeyEncodingSortsNumerically) {
    std::vector<std::int64_t> values = {std::numeric_limits<std::int64_t>::min(), -1000, -1, 0, 1, 255, 256,
                                        1000, std::numeric_limits<std::int64_t>::max()};
    for (std::size_t i = 0; i < values.size(); ++i) {
        std::string a = EncodeInt64Key(values[i]);
        EXPECT_EQ(DecodeInt64Key(a.data()), values[i]);
        for (std::size_t j = 0; j < values.size(); ++j) {
            std::string b = EncodeInt64Key(values[j]);
            int c = CompareKeys(a.data(), b.data(), 8);
            EXPECT_EQ(c < 0, values[i] < values[j]) << values[i] << " vs " << values[j];
            EXPECT_EQ(c == 0, values[i] == values[j]);
        }
    }
}


// A node lives in a whole page buffer: its arrays run past the struct.
struct alignas(8) PageBuffer {
    char bytes[kPageSize] = {};
};


TEST(BPlusTreeNodeTest, LeafLowerBoundAndLookup) {
    PageBuffer page;
    LeafNode& leaf = *reinterpret_cast<LeafNode*>(page.bytes);
    leaf.Init(8);

    leaf.InsertAt(0, EncodeInt64Key(30).data(), 300);
    leaf.InsertAt(0, EncodeInt64Key(10).data(), 100);
    leaf.InsertAt(1, EncodeInt64Key(20).data(), 200);   // in the middle: shifts 30 right
    ASSERT_EQ(leaf.Size(), 3);

    auto lb = [&](std::int64_t k) { return leaf.LowerBound(EncodeInt64Key(k).data()); };
    auto find = [&](std::int64_t k) { return leaf.Lookup(EncodeInt64Key(k).data()); };
    EXPECT_EQ(lb(5), 0);
    EXPECT_EQ(lb(10), 0);
    EXPECT_EQ(lb(15), 1);
    EXPECT_EQ(lb(30), 2);
    EXPECT_EQ(lb(35), 3);   // past the end

    EXPECT_EQ(find(20), 200);
    EXPECT_EQ(find(25), std::nullopt);
    EXPECT_EQ(find(35), std::nullopt);

    leaf.RemoveAt(0);
    EXPECT_EQ(DecodeInt64Key(leaf.KeyAt(0)), 20);
    EXPECT_EQ(leaf.ValueAt(1), 300);
}


TEST(BPlusTreeNodeTest, InternalChildIndexBoundaries) {
    PageBuffer page;
    InternalNode& node = *reinterpret_cast<InternalNode*>(page.bytes);
    node.Init(8);

    // children: c0 | 10 | c1 | 20 | c2 | 30 | c3
    node.SetChildAt(0, 100);
    node.header.size = 1;
    node.InsertAt(1, EncodeInt64Key(10).data(), 101);
    node.InsertAt(2, EncodeInt64Key(20).data(), 102);
    node.InsertAt(3, EncodeInt64Key(30).data(), 103);

    auto child = [&](std::int64_t k) { return node.ChildIndex(EncodeInt64Key(k).data()); };
    EXPECT_EQ(child(5), 0);    // below every separator
    EXPECT_EQ(child(10), 1);   // equal to separator: go RIGHT
    EXPECT_EQ(child(19), 1);
    EXPECT_EQ(child(20), 2);
    EXPECT_EQ(child(30), 3);
    EXPECT_EQ(child(99), 3);
    EXPECT_EQ(node.ChildFor(EncodeInt64Key(25).data()), 102);
}


// ---------------------------------------------------------------
// Tree-level tests: trees are built by hand, bottom-up, so search is
// tested independently of Insert. Like building a segment tree from its leaves.
// ---------------------------------------------------------------

class BPlusTreeSearchTest : public ::testing::Test {
protected:
    void SetUp() override {
        path_ = "bptree_search_" + std::to_string(::getpid()) + "_" +
                ::testing::UnitTest::GetInstance()->current_test_info()->name() +
                ".db";
        std::remove(path_.c_str());
    }

    void TearDown() override {
        std::remove(path_.c_str());
    }

    std::string path_;
};


// Value stored for each key, so lookups can be checked exactly.
ValueType ValueFor(KeyType key) {
    return key * 10 + 7;
}


// Builds a valid B+ tree from sorted unique keys and points the tree's
// header at the root. leaf_fill keys per leaf, fanout children per node.
void BuildTree(BufferPoolManager* bpm, const BPlusTree& tree,
               const std::vector<KeyType>& keys, int leaf_fill, int fanout) {
    // Each entry: (smallest key under this node, its page id)
    std::vector<std::pair<KeyType, page_id_t>> level;

    // Leaves, linked left to right.
    PageGuard prev;

    for (std::size_t start = 0; start < keys.size(); start += leaf_fill) {
        page_id_t pid;
        PageGuard guard = NewPageGuard(bpm, &pid);

        LeafNode* leaf = guard.As<LeafNode>();
        leaf->Init(8);

        std::size_t end = std::min(keys.size(), start + leaf_fill);

        for (std::size_t i = start; i < end; ++i) {
            leaf->InsertAt(leaf->Size(), EncodeInt64Key(keys[i]).data(), ValueFor(keys[i]));
        }

        if (prev.IsValid()) {
            prev.As<LeafNode>()->header.next_leaf = pid;
            prev.MarkDirty();
        }

        guard.MarkDirty();
        level.push_back({keys[start], pid});
        prev = std::move(guard);
    }

    prev.Release();

    // Internal levels until a single root remains.
    while (level.size() > 1) {
        std::vector<std::pair<KeyType, page_id_t>> parents;

        for (std::size_t start = 0; start < level.size(); start += fanout) {
            page_id_t pid;
            PageGuard guard = NewPageGuard(bpm, &pid);

            InternalNode* node = guard.As<InternalNode>();
            node->Init(8);

            std::size_t end = std::min(level.size(), start + fanout);

            for (std::size_t i = start; i < end; ++i) {
                if (node->Size() == 0) {
                    node->SetChildAt(0, level[i].second);   // child 0 has no separator
                    node->header.size = 1;
                } else {
                    // separator = smallest key of that child
                    node->InsertAt(node->Size(), EncodeInt64Key(level[i].first).data(), level[i].second);
                }
            }

            guard.MarkDirty();
            parents.push_back({level[start].first, pid});
        }

        level = std::move(parents);
    }

    PageGuard header = FetchPageGuard(bpm, tree.HeaderPageId());
    header.As<TreeHeaderPage>()->root_page_id = level[0].second;
    header.MarkDirty();
}


std::vector<KeyType> EvenKeys(int n) {
    std::vector<KeyType> keys(n);

    for (int i = 0; i < n; ++i) {
        keys[i] = 2 * i;  // 0, 2, 4, ... so every odd key is absent
    }
    return keys;
}


// The dashboard's search animation: the path goes root -> leaf, one page
// per level, and ends at the leaf holding the key.
TEST_F(BPlusTreeSearchTest, SearchPathGoesFromRootToTheKeysLeaf) {
    DiskManager dm(path_);
    BufferPoolManager bpm(64, &dm);
    BPlusTree tree(&bpm);
    BPlusTree* tree_ = &tree;
    EXPECT_TRUE(tree_->SearchPath(EncodeInt64Key(5)).pages.empty());   // empty tree
    for (std::int64_t k = 0; k < 20000; ++k) ASSERT_TRUE(tree_->Insert(k, k * 10));
    for (std::int64_t k : {0, 7777, 19999, 25000}) {
        BPlusTree::SearchPathResult r = tree_->SearchPath(EncodeInt64Key(k));
        ASSERT_EQ(static_cast<int>(r.pages.size()), tree_->Height()) << k;
        EXPECT_EQ(r.pages.front(), tree_->RootPageId());
        PageGuard leaf = FetchPageRead(&bpm, r.pages.back());
        const LeafNode* node = leaf.As<LeafNode>();
        if (k < 20000) {
            ASSERT_LT(r.leaf_index, node->Size());
            EXPECT_EQ(node->KeyString(r.leaf_index), EncodeInt64Key(k));
        } else {
            EXPECT_EQ(r.leaf_index, node->Size());   // past the largest key: end of the last leaf
        }
    }
}


TEST_F(BPlusTreeSearchTest, EmptyTree) {
    DiskManager dm(path_);
    BufferPoolManager bpm(8, &dm);
    BPlusTree tree(&bpm);

    EXPECT_TRUE(tree.IsEmpty());
    EXPECT_EQ(tree.Height(), 0);
    EXPECT_EQ(tree.Find(42), std::nullopt);
}


TEST_F(BPlusTreeSearchTest, SingleLeafTree) {
    DiskManager dm(path_);
    BufferPoolManager bpm(8, &dm);
    BPlusTree tree(&bpm);

    BuildTree(&bpm, tree, EvenKeys(100), kLeafCapacity, kInternalCapacity);

    EXPECT_EQ(tree.Height(), 1);
    EXPECT_EQ(tree.Find(0), ValueFor(0));
    EXPECT_EQ(tree.Find(198), ValueFor(198));
    EXPECT_EQ(tree.Find(99), std::nullopt);
}


// 1000 keys, 10 per leaf, 10 children per node -> 100 leaves, 10 internal
// nodes, 1 root: height 3. Pool of 16 frames forces evictions mid-search.
TEST_F(BPlusTreeSearchTest, ThreeLevelTreeFindsEveryKey) {
    DiskManager dm(path_);
    BufferPoolManager bpm(16, &dm);
    BPlusTree tree(&bpm);

    BuildTree(&bpm, tree, EvenKeys(1000), 10, 10);

    EXPECT_EQ(tree.Height(), 3);

    for (KeyType k = 0; k < 2000; k += 2) {
        ASSERT_EQ(tree.Find(k), ValueFor(k)) << "key " << k;
    }

    for (KeyType k = 1; k < 2000; k += 2) {
        ASSERT_EQ(tree.Find(k), std::nullopt) << "key " << k;
    }

    EXPECT_EQ(tree.Find(-5), std::nullopt);    // below the smallest key
    EXPECT_EQ(tree.Find(5000), std::nullopt);  // above the largest key

    EXPECT_GT(bpm.Misses(), 0u);  // pages really were evicted and re-read
}


// Proves the cost model: one Find = 1 header page + Height() node pages.
TEST_F(BPlusTreeSearchTest, FindTouchesHeaderPlusOnePagePerLevel) {
    DiskManager dm(path_);
    BufferPoolManager bpm(64, &dm);
    BPlusTree tree(&bpm);

    BuildTree(&bpm, tree, EvenKeys(1000), 10, 10);

    std::uint64_t before = bpm.Hits() + bpm.Misses();
    tree.Find(777);
    std::uint64_t after = bpm.Hits() + bpm.Misses();

    EXPECT_EQ(after - before, 1u + 3u);
}


// After many searches every frame must be evictable again: no pin leaks.
TEST_F(BPlusTreeSearchTest, NoPinsLeakedAfterSearches) {
    DiskManager dm(path_);
    BufferPoolManager bpm(16, &dm);
    BPlusTree tree(&bpm);

    BuildTree(&bpm, tree, EvenKeys(1000), 10, 10);

    for (KeyType k = 0; k < 2000; ++k) {
        tree.Find(k);
    }

    // If any frame were still pinned, one of these would throw.
    for (std::size_t i = 0; i < bpm.PoolSize(); ++i) {
        page_id_t pid;
        ASSERT_NO_THROW(bpm.NewPage(&pid)) << "frame " << i;
    }
}


TEST_F(BPlusTreeSearchTest, TreeReopensFromHeaderPage) {
    page_id_t header_id;

    {
        DiskManager dm(path_);
        BufferPoolManager bpm(16, &dm);
        BPlusTree tree(&bpm);

        BuildTree(&bpm, tree, EvenKeys(1000), 10, 10);
        header_id = tree.HeaderPageId();
    }  // pool flushes everything to disk

    DiskManager dm(path_);
    BufferPoolManager bpm(16, &dm);
    BPlusTree tree(&bpm, header_id);

    EXPECT_EQ(tree.Height(), 3);
    EXPECT_EQ(tree.Find(1234), ValueFor(1234));
    EXPECT_EQ(tree.Find(1235), std::nullopt);
}


// Random keys with random gaps, odd node sizes, random queries,
// checked against std::set.
TEST_F(BPlusTreeSearchTest, RandomQueriesMatchStdSet) {
    DiskManager dm(path_);
    BufferPoolManager bpm(32, &dm);
    BPlusTree tree(&bpm);

    std::mt19937_64 rng(99);
    std::uniform_int_distribution<KeyType> key_dist(-1000000, 1000000);

    std::set<KeyType> truth;
    while (truth.size() < 5000) {
        truth.insert(key_dist(rng));
    }

    std::vector<KeyType> keys(truth.begin(), truth.end());
    BuildTree(&bpm, tree, keys, 7, 5);

    EXPECT_GE(tree.Height(), 4);

    for (int i = 0; i < 20000; ++i) {
        KeyType q = key_dist(rng);

        std::optional<ValueType> expected;
        if (truth.count(q)) {
            expected = ValueFor(q);
        }

        ASSERT_EQ(tree.Find(q), expected) << "query " << q;
    }

    for (KeyType k : keys) {
        ASSERT_EQ(tree.Find(k), ValueFor(k)) << "key " << k;
    }
}

}  // namespace
}  // namespace minidb
