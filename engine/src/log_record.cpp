#include "minidb/log_record.h"

#include <cstring>
#include <sstream>

#include "minidb/b_plus_tree_page.h"   // DecodeInt64Key
#include "minidb/crc32.h"

namespace minidb {

namespace {

// Appends the raw bytes of a trivially copyable value (an integer).
template <typename T>
void Put(std::vector<char>* out, T value) {
    const char* p = reinterpret_cast<const char*>(&value);
    out->insert(out->end(), p, p + sizeof(T));
}

// Reads values back in the same order, with bounds checks. Every Get
// returns false instead of reading past the end of the record, so a
// corrupted size field can never make us read outside the buffer.
class Reader {
public:
    Reader(const char* data, std::size_t size) : data_(data), size_(size) {}

    template <typename T>
    bool Get(T* value) {
        if (pos_ + sizeof(T) > size_) {
            return false;
        }
        std::memcpy(value, data_ + pos_, sizeof(T));
        pos_ += sizeof(T);
        return true;
    }

    bool GetBytes(std::vector<char>* out, std::size_t n) {
        if (pos_ + n > size_) {
            return false;
        }
        out->assign(data_ + pos_, data_ + pos_ + n);
        pos_ += n;
        return true;
    }

    bool AtEnd() const { return pos_ == size_; }

private:
    const char* data_;
    std::size_t size_;
    std::size_t pos_ = 0;
};

bool IsKnownType(std::uint16_t t) {
    return t >= static_cast<std::uint16_t>(LogRecordType::kBegin) &&
           t <= static_cast<std::uint16_t>(LogRecordType::kCheckpoint);
}

}  // namespace


const char* ToString(LogRecordType type) {
    switch (type) {
        case LogRecordType::kBegin: return "BEGIN";
        case LogRecordType::kCommit: return "COMMIT";
        case LogRecordType::kAbort: return "ABORT";
        case LogRecordType::kPageWrite: return "PAGE_WRITE";
        case LogRecordType::kClrPage: return "CLR_PAGE";
        case LogRecordType::kOpEnd: return "OP_END";
        case LogRecordType::kClr: return "CLR";
        case LogRecordType::kCheckpoint: return "CHECKPOINT";
        case LogRecordType::kInvalid: break;
    }
    return "INVALID";
}


std::string LogRecord::Describe() const {
    std::ostringstream s;
    s << "LSN " << lsn << " txn " << txn_id << " " << ToString(type);

    switch (type) {
        case LogRecordType::kPageWrite:
        case LogRecordType::kClrPage:
            s << " page " << page_id << " bytes [" << offset << ", " << offset + after.size() << ")";
            if (type == LogRecordType::kClrPage) s << " undo_next " << undo_next;
            break;
        case LogRecordType::kOpEnd:
            if (op == OpKind::kHeapInsert || op == OpKind::kHeapDelete) {
                s << (op == OpKind::kHeapInsert ? " heap insert" : " heap delete") << " row (" << op_page << ","
                  << value << ") undo_next " << undo_next;
                break;
            }
            s << (op == OpKind::kInsert ? " insert" : " remove") << " key ";
            if (key.size() == 8) {
                s << DecodeInt64Key(key.data());   // an int64 tree: show the number
            } else {
                s << key.size() << " bytes";
            }
            s << " (tree " << op_page << ") undo_next " << undo_next;
            break;
        case LogRecordType::kClr:
            s << " undo_next " << undo_next;
            break;
        case LogRecordType::kCheckpoint:
            s << " active txns " << active_txns.size() << " next txn id " << next_txn_id;
            break;
        default:
            break;
    }
    return s.str();
}


void SerializeLogRecord(LogRecord& r, std::vector<char>* out) {
    const std::size_t start = out->size();

    // Header with size and crc as placeholders; both are patched below.
    Put<std::uint32_t>(out, 0);
    Put<std::uint32_t>(out, 0);
    Put<std::uint64_t>(out, r.lsn);
    Put<std::uint64_t>(out, r.prev_lsn);
    Put<std::uint64_t>(out, r.txn_id);
    Put<std::uint16_t>(out, static_cast<std::uint16_t>(r.type));
    out->insert(out->end(), 6, 0);   // reserved

    switch (r.type) {
        case LogRecordType::kPageWrite:
            Put<std::int32_t>(out, r.page_id);
            Put<std::uint16_t>(out, r.offset);
            Put<std::uint16_t>(out, static_cast<std::uint16_t>(r.after.size()));
            out->insert(out->end(), r.before.begin(), r.before.end());
            out->insert(out->end(), r.after.begin(), r.after.end());
            break;
        case LogRecordType::kClrPage:
            Put<std::int32_t>(out, r.page_id);
            Put<std::uint16_t>(out, r.offset);
            Put<std::uint16_t>(out, static_cast<std::uint16_t>(r.after.size()));
            Put<std::uint64_t>(out, r.undo_next);
            out->insert(out->end(), r.after.begin(), r.after.end());
            break;
        case LogRecordType::kOpEnd:
            Put<std::uint8_t>(out, static_cast<std::uint8_t>(r.op));
            out->insert(out->end(), 1, 0);   // padding
            Put<std::uint16_t>(out, static_cast<std::uint16_t>(r.key.size()));
            Put<std::int32_t>(out, r.op_page);
            Put<std::int64_t>(out, r.value);
            Put<std::uint64_t>(out, r.undo_next);
            out->insert(out->end(), r.key.begin(), r.key.end());
            break;
        case LogRecordType::kClr:
            Put<std::uint64_t>(out, r.undo_next);
            break;
        case LogRecordType::kCheckpoint:
            Put<std::uint64_t>(out, r.next_txn_id);
            Put<std::uint32_t>(out, static_cast<std::uint32_t>(r.active_txns.size()));
            for (const auto& [id, last] : r.active_txns) {
                Put<std::uint64_t>(out, id);
                Put<std::uint64_t>(out, last);
            }
            break;
        default:   // kBegin, kCommit, kAbort: header only
            break;
    }

    r.size = static_cast<std::uint32_t>(out->size() - start);
    std::memcpy(out->data() + start, &r.size, sizeof(r.size));

    // CRC over the whole record while the crc field is still 0.
    std::uint32_t crc = Crc32(out->data() + start, r.size);
    std::memcpy(out->data() + start + 4, &crc, sizeof(crc));
}


std::optional<LogRecord> DeserializeLogRecord(const char* data, std::size_t available) {
    if (available < kLogRecordHeaderSize) {
        return std::nullopt;
    }

    std::uint32_t size;
    std::uint32_t stored_crc;
    std::memcpy(&size, data, 4);
    std::memcpy(&stored_crc, data + 4, 4);

    // A torn or zero-filled tail usually shows up here: size 0, or a size
    // that runs past the bytes we actually have.
    if (size < kLogRecordHeaderSize || size > kMaxLogRecordSize || size > available) {
        return std::nullopt;
    }

    // Recompute the CRC with the crc field zeroed, without modifying `data`.
    std::vector<char> copy(data, data + size);
    std::memset(copy.data() + 4, 0, 4);
    if (Crc32(copy.data(), size) != stored_crc) {
        return std::nullopt;
    }

    LogRecord r;
    r.size = size;
    Reader in(data, size);
    std::uint32_t skip32;
    std::uint16_t type;
    in.Get(&skip32);
    in.Get(&skip32);
    in.Get(&r.lsn);
    in.Get(&r.prev_lsn);
    in.Get(&r.txn_id);
    in.Get(&type);
    std::uint16_t pad16;
    std::uint32_t pad32;
    in.Get(&pad16);
    in.Get(&pad32);

    if (!IsKnownType(type)) {
        return std::nullopt;
    }
    r.type = static_cast<LogRecordType>(type);

    bool ok = true;
    std::uint16_t len = 0;

    switch (r.type) {
        case LogRecordType::kPageWrite:
            ok = in.Get(&r.page_id) && in.Get(&r.offset) && in.Get(&len) &&
                 in.GetBytes(&r.before, len) && in.GetBytes(&r.after, len);
            break;
        case LogRecordType::kClrPage:
            ok = in.Get(&r.page_id) && in.Get(&r.offset) && in.Get(&len) &&
                 in.Get(&r.undo_next) && in.GetBytes(&r.after, len);
            break;
        case LogRecordType::kOpEnd: {
            std::uint8_t op = 0;
            std::uint8_t pad = 0;
            std::uint16_t key_len = 0;
            std::vector<char> key;
            ok = in.Get(&op) && in.Get(&pad) && in.Get(&key_len) && in.Get(&r.op_page) &&
                 in.Get(&r.value) && in.Get(&r.undo_next) && in.GetBytes(&key, key_len);
            r.op = static_cast<OpKind>(op);
            r.key.assign(key.begin(), key.end());
            break;
        }
        case LogRecordType::kClr:
            ok = in.Get(&r.undo_next);
            break;
        case LogRecordType::kCheckpoint: {
            std::uint32_t n = 0;
            ok = in.Get(&r.next_txn_id) && in.Get(&n);
            for (std::uint32_t i = 0; ok && i < n; ++i) {
                txn_id_t id = 0;
                lsn_t last = 0;
                ok = in.Get(&id) && in.Get(&last);
                r.active_txns.emplace_back(id, last);
            }
            break;
        }
        default:
            break;
    }

    // Every byte must be accounted for: a record that is longer or shorter
    // than its type says is corrupt, even if the CRC happened to match.
    if (!ok || !in.AtEnd()) {
        return std::nullopt;
    }
    if (r.type == LogRecordType::kPageWrite || r.type == LogRecordType::kClrPage) {
        if (r.offset + static_cast<std::size_t>(len) > kPageSize) {
            return std::nullopt;
        }
    }
    return r;
}

}  // namespace minidb
