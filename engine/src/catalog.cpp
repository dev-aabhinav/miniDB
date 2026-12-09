#include "minidb/catalog.h"

#include <algorithm>
#include <cstring>
#include <functional>

#include "minidb/database.h"
#include "minidb/page_guard.h"
#include "minidb/slotted_page.h"

namespace minidb {

// Page 0: [page LSN 8][magic 8]["first pages" 3 x 4].
struct Catalog::HeaderPage {
    PageHeader page;
    char magic[8];
    page_id_t tables_first;
    page_id_t columns_first;
    page_id_t indexes_first;
};

namespace {

constexpr char kMagic[8] = {'M', 'D', 'B', 'C', 'A', 'T', '0', '1'};

const Schema& TablesSchema() {
    static const Schema s({Column::Integer("id", false), Column::Varchar("name", 64, false),
                           Column::Integer("first_page", false)});
    return s;
}
const Schema& ColumnsSchema() {
    static const Schema s({Column::Integer("table_id", false), Column::Integer("position", false),
                           Column::Varchar("name", 64, false), Column::Integer("type", false),
                           Column::Integer("length", false), Column::Integer("nullable", false)});
    return s;
}
const Schema& IndexesSchema() {
    static const Schema s({Column::Integer("id", false), Column::Varchar("name", 64, false),
                           Column::Integer("table_id", false), Column::Varchar("columns", 100, false),
                           Column::Integer("is_unique", false), Column::Integer("tree_header", false)});
    return s;
}

bool IsUserName(const std::string& name) {
    if (name.empty() || name.size() > 64 || name.rfind("mdb_", 0) == 0) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || c == '_' || (i > 0 && c >= '0' && c <= '9'))) return false;
    }
    return true;
}

// Runs `body` in a fresh transaction and commits it; aborts it (undoing
// everything it logged) if body throws, then rethrows.
template <typename F>
void InTransaction(Database* db, F body) {
    Transaction* txn = db->Begin();
    try {
        body(txn);
    } catch (...) {
        db->Abort(txn);
        throw;
    }
    db->Commit(txn);
}

}  // namespace


std::string IndexInfo::ColumnList() const {
    std::string out;
    for (std::size_t i = 0; i < columns.size(); ++i) {
        if (i > 0) out += ", ";
        out += table->schema.At(columns[i]).name;
    }
    return out;
}


std::function<bool(txn_id_t)> Catalog::FinishedCheck() const {
    TransactionManager* txns = db_->Txns();
    return [txns](txn_id_t id) { return !txns->IsActive(id); };
}


Catalog::Catalog(Database* db) : db_(db) {
    BufferPoolManager* bpm = db_->Bpm();
    if (bpm->GetDiskManager()->NumPages() == 0) {
        Bootstrap(false);
        return;
    }
    bool initialized;
    bool all_zero = true;
    {
        PageGuard page = FetchPageRead(bpm, kHeaderPage);
        initialized = std::memcmp(page.As<HeaderPage>()->magic, kMagic, sizeof(kMagic)) == 0;
        for (std::size_t i = kPageHeaderSize; i < kPageSize && !initialized; ++i) {
            all_zero = all_zero && page.Data()[i] == 0;
        }
    }
    if (initialized) {
        Load();
    } else if (all_zero) {
        // A crash during the first bootstrap: its page writes were undone.
        Bootstrap(true);
    } else {
        throw std::runtime_error("page 0 is not a miniDB database header (a database from before M5?)");
    }
}


void Catalog::Bootstrap(bool page_exists) {
    // Runs inside Database's constructor, before any other thread can exist,
    // so no checkpoint can run concurrently: page 0 can stay latched while
    // the three heaps are created (each takes the checkpoint latch itself).
    BufferPoolManager* bpm = db_->Bpm();
    InTransaction(db_, [&](Transaction* txn) {
        page_id_t pid = kHeaderPage;
        PageGuard page = page_exists ? FetchPageWrite(bpm, kHeaderPage) : NewPageWrite(bpm, &pid);
        if (pid != kHeaderPage) {
            throw std::logic_error("catalog bootstrap: the header page must be page 0");
        }
        page.BeginWrite(txn);
        sys_tables_ = std::make_unique<TableHeap>(bpm, kInvalidPageId, txn);
        sys_columns_ = std::make_unique<TableHeap>(bpm, kInvalidPageId, txn);
        sys_indexes_ = std::make_unique<TableHeap>(bpm, kInvalidPageId, txn);

        HeaderPage* h = page.As<HeaderPage>();
        std::memcpy(h->magic, kMagic, sizeof(kMagic));
        h->tables_first = sys_tables_->FirstPageId();
        h->columns_first = sys_columns_->FirstPageId();
        h->indexes_first = sys_indexes_->FirstPageId();
        page.LogPending();
    });
    for (TableHeap* heap : {sys_tables_.get(), sys_columns_.get(), sys_indexes_.get()}) {
        heap->SetFinishedCheck(FinishedCheck());
    }
}


void Catalog::Load() {
    BufferPoolManager* bpm = db_->Bpm();
    {
        PageGuard page = FetchPageRead(bpm, kHeaderPage);
        const HeaderPage* h = page.As<HeaderPage>();
        sys_tables_ = std::make_unique<TableHeap>(bpm, h->tables_first);
        sys_columns_ = std::make_unique<TableHeap>(bpm, h->columns_first);
        sys_indexes_ = std::make_unique<TableHeap>(bpm, h->indexes_first);
    }
    for (TableHeap* heap : {sys_tables_.get(), sys_columns_.get(), sys_indexes_.get()}) {
        heap->SetFinishedCheck(FinishedCheck());
    }

    // Columns of every table, by table id, placed at their positions.
    std::unordered_map<std::int64_t, std::vector<Column>> columns;
    for (const auto& [rid, bytes] : sys_columns_->ScanAll()) {
        Row r = DecodeRow(ColumnsSchema(), bytes);
        std::vector<Column>& cols = columns[r[0].integer];
        std::size_t pos = static_cast<std::size_t>(r[1].integer);
        if (cols.size() <= pos) cols.resize(pos + 1);
        cols[pos] = Column{r[2].text, static_cast<TypeId>(r[3].integer), static_cast<std::uint16_t>(r[4].integer),
                           r[5].integer != 0};
    }

    // Heap order is insertion order only until rows get deleted; sort by id
    // so Tables() lists tables in creation order.
    std::vector<Row> table_rows;
    for (const auto& [rid, bytes] : sys_tables_->ScanAll()) table_rows.push_back(DecodeRow(TablesSchema(), bytes));
    std::sort(table_rows.begin(), table_rows.end(), [](const Row& a, const Row& b) { return a[0].integer < b[0].integer; });
    std::unordered_map<std::int64_t, TableInfo*> by_id;
    for (const Row& r : table_rows) {
        auto t = std::make_unique<TableInfo>();
        t->id = r[0].integer;
        t->name = r[1].text;
        t->schema = Schema(columns.at(t->id));
        t->heap = std::make_unique<TableHeap>(bpm, static_cast<page_id_t>(r[2].integer));
        t->heap->SetFinishedCheck(FinishedCheck());
        next_table_id_ = std::max(next_table_id_, t->id + 1);
        by_id[t->id] = t.get();
        tables_.push_back(std::move(t));
    }

    std::vector<Row> index_rows;
    for (const auto& [rid, bytes] : sys_indexes_->ScanAll()) index_rows.push_back(DecodeRow(IndexesSchema(), bytes));
    std::sort(index_rows.begin(), index_rows.end(), [](const Row& a, const Row& b) { return a[0].integer < b[0].integer; });
    for (const Row& r : index_rows) {
        std::vector<std::size_t> cols;
        std::string list = r[3].text;   // "0,2"
        std::size_t start = 0;
        while (start < list.size()) {
            std::size_t comma = list.find(',', start);
            cols.push_back(static_cast<std::size_t>(std::stoul(list.substr(start, comma - start))));
            start = (comma == std::string::npos) ? list.size() : comma + 1;
        }
        auto tree = std::make_unique<BPlusTree>(bpm, static_cast<page_id_t>(r[5].integer));
        indexes_.push_back(std::make_unique<IndexInfo>(r[0].integer, r[1].text, by_id.at(r[2].integer), cols,
                                                       r[4].integer != 0, std::move(tree)));
        next_index_id_ = std::max(next_index_id_, r[0].integer + 1);
    }
}


TableInfo* Catalog::CreateTable(const std::string& name, const Schema& schema) {
    std::lock_guard<std::mutex> ddl(ddl_mu_);
    if (!IsUserName(name)) {
        throw std::invalid_argument("invalid table name '" + name + "' (lowercase letters, digits, _; not mdb_...)");
    }
    if (GetTable(name) != nullptr) {
        throw std::invalid_argument("table '" + name + "' already exists");
    }
    if (schema.MaxRowSize() > kMaxRowSize) {
        throw std::invalid_argument("rows of this table could be " + std::to_string(schema.MaxRowSize()) +
                                    " bytes; a page holds at most " + std::to_string(kMaxRowSize));
    }

    auto t = std::make_unique<TableInfo>();
    t->id = next_table_id_;
    t->name = name;
    t->schema = schema;
    InTransaction(db_, [&](Transaction* txn) {
        t->heap = std::make_unique<TableHeap>(db_->Bpm(), kInvalidPageId, txn);
        sys_tables_->Insert(EncodeRow(TablesSchema(), {Value::Integer(t->id), Value::Varchar(name),
                                                       Value::Integer(t->heap->FirstPageId())}),
                            txn);
        for (std::size_t i = 0; i < schema.NumColumns(); ++i) {
            const Column& c = schema.At(i);
            sys_columns_->Insert(
                EncodeRow(ColumnsSchema(),
                          {Value::Integer(t->id), Value::Integer(static_cast<std::int64_t>(i)), Value::Varchar(c.name),
                           Value::Integer(static_cast<std::int64_t>(c.type)), Value::Integer(c.length),
                           Value::Integer(c.nullable ? 1 : 0)}),
                txn);
        }
    });
    t->heap->SetFinishedCheck(FinishedCheck());

    std::unique_lock<std::shared_mutex> lock(mu_);
    ++next_table_id_;
    tables_.push_back(std::move(t));
    return tables_.back().get();
}


IndexInfo* Catalog::CreateIndex(const std::string& name, const std::string& table_name,
                                const std::vector<std::string>& column_names, bool unique) {
    std::lock_guard<std::mutex> ddl(ddl_mu_);
    if (!IsUserName(name)) {
        throw std::invalid_argument("invalid index name '" + name + "'");
    }
    if (GetIndex(name) != nullptr) {
        throw std::invalid_argument("index '" + name + "' already exists");
    }
    TableInfo* table = GetTable(table_name);
    if (table == nullptr) {
        throw std::invalid_argument("no table '" + table_name + "'");
    }
    std::vector<std::size_t> cols;
    std::string col_list;
    for (const std::string& c : column_names) {
        std::optional<std::size_t> pos = table->schema.IndexOf(c);
        if (!pos) throw std::invalid_argument("table '" + table_name + "' has no column '" + c + "'");
        cols.push_back(*pos);
        col_list += (col_list.empty() ? "" : ",") + std::to_string(*pos);
    }
    IndexKeyCodec codec(table->schema, cols, unique);   // validates columns and key size

    IndexInfo* result = nullptr;
    InTransaction(db_, [&](Transaction* txn) {
        // Wait until no running transaction uses the table, and keep everyone
        // out while the index is built and published.
        db_->Locks()->Lock(txn, table->LockId(), LockMode::kExclusive);

        auto tree = std::make_unique<BPlusTree>(db_->Bpm(), kInvalidPageId, 0, 0, txn,
                                                static_cast<int>(codec.KeySize()));
        std::string error;
        table->heap->Scan([&](RID rid, const std::string& bytes) {
            if (!tree->Insert(codec.Encode(DecodeRow(table->schema, bytes), rid), rid.Pack(), txn)) {
                error = "cannot create unique index '" + name + "': duplicate value in (" + col_list + ")";
                return false;
            }
            return true;
        });
        if (!error.empty()) {
            throw DuplicateKeyError(error);   // InTransaction aborts: the half-built tree is rolled back
        }
        std::int64_t id = next_index_id_;
        sys_indexes_->Insert(
            EncodeRow(IndexesSchema(), {Value::Integer(id), Value::Varchar(name), Value::Integer(table->id),
                                        Value::Varchar(col_list), Value::Integer(unique ? 1 : 0),
                                        Value::Integer(tree->HeaderPageId())}),
            txn);

        // Publish before the commit releases the table lock (see the header).
        std::unique_lock<std::shared_mutex> lock(mu_);
        ++next_index_id_;
        indexes_.push_back(std::make_unique<IndexInfo>(id, name, table, cols, unique, std::move(tree)));
        result = indexes_.back().get();
    });
    return result;
}


void Catalog::DropTable(const std::string& name) {
    std::lock_guard<std::mutex> ddl(ddl_mu_);
    TableInfo* table = GetTable(name);
    if (table == nullptr) {
        throw std::invalid_argument("no table '" + name + "'");
    }
    InTransaction(db_, [&](Transaction* txn) {
        // Wait until nobody uses the table; keep everyone out until the commit.
        db_->Locks()->Lock(txn, table->LockId(), LockMode::kExclusive);

        // Its rows in the three system tables.
        auto delete_where = [&](TableHeap* heap, const Schema& schema, std::size_t id_column) {
            for (const auto& [rid, bytes] : heap->ScanAll()) {
                if (DecodeRow(schema, bytes)[id_column].integer == table->id) heap->Delete(rid, txn);
            }
        };
        delete_where(sys_tables_.get(), TablesSchema(), 0);
        delete_where(sys_columns_.get(), ColumnsSchema(), 0);
        delete_where(sys_indexes_.get(), IndexesSchema(), 2);

        // Unpublish before the commit releases the lock (as CreateIndex
        // publishes before it): whoever gets the table lock next finds the
        // flag set.
        std::unique_lock<std::shared_mutex> lock(mu_);
        table->dropped = true;
        for (auto it = indexes_.begin(); it != indexes_.end();) {
            if ((*it)->table == table) {
                dropped_indexes_.push_back(std::move(*it));
                it = indexes_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = tables_.begin(); it != tables_.end(); ++it) {
            if (it->get() == table) {
                dropped_tables_.push_back(std::move(*it));
                tables_.erase(it);
                break;
            }
        }
    });
}


TableInfo* Catalog::GetTable(std::string_view name) const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    for (const auto& t : tables_) {
        if (t->name == name) return t.get();
    }
    return nullptr;
}


IndexInfo* Catalog::GetIndex(std::string_view name) const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    for (const auto& i : indexes_) {
        if (i->name == name) return i.get();
    }
    return nullptr;
}


std::vector<TableInfo*> Catalog::Tables() const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    std::vector<TableInfo*> out;
    for (const auto& t : tables_) out.push_back(t.get());
    return out;
}


std::vector<IndexInfo*> Catalog::IndexesOf(const TableInfo* table) const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    std::vector<IndexInfo*> out;
    for (const auto& i : indexes_) {
        if (i->table == table) out.push_back(i.get());
    }
    return out;
}

}  // namespace minidb
