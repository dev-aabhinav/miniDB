# 0025: Index keys are fixed-size byte strings ordered by memcmp

- **Status:** Accepted
- **Date:** 2026-12-09
- **Milestone:** M5

## Context
Until M4 the B+ tree mapped unique `int64` keys to `int64` values, and the OP_END undo record stored an
`int64` key. M5 adds secondary indexes on any column (INTEGER or VARCHAR), on several columns, with
duplicate values allowed unless the index is UNIQUE.

## Decision
- A tree's keys are byte strings of **one fixed size per tree** (1 to 256 bytes, stored in its header
  page), compared with **memcmp**. Node arrays are sized from the key size and reached through accessors.
- Column values are **encoded so that memcmp order equals value order** (`key_codec.h`): per column a
  null flag (NULL sorts first), then INTEGER as 8 bytes big-endian with the sign bit flipped, VARCHAR(n)
  as n bytes padded with 0x00 (so VARCHAR values may not contain NUL bytes).
- Every key ends with an 8-byte **suffix**: the row's RID (non-unique index: makes duplicates distinct),
  or zeros (UNIQUE index: equal values give equal keys, and the tree's own duplicate refusal becomes the
  uniqueness check). A key with a NULL column gets its RID even in a unique index (NULL is not equal to NULL).
- The old int64 API remains as thin wrappers (`EncodeInt64Key`), so all earlier code and tests are unchanged.
- OP_END records carry the key bytes (`key_len:u16 | key[key_len]`).

## Alternatives considered
| Option | Why rejected |
|---|---|
| Keep int64 keys; index INTEGER columns only | Simple, but no string or multi-column indexes; duplicates would need packing (value, RID) into 64 bits. |
| Variable-length keys with slotted index nodes | Saves space for short strings, but node splits by bytes, prefix handling and a much more complex node format. Fixed size is enough for VARCHAR(n <= 200). |
| A comparator function per index (typed comparison) | Every comparison would decode values and branch on types; memcmp is one tight loop and needs no knowledge of the schema inside the tree. |
| Duplicates as a list of RIDs per key | Needs overflow pages for popular values; the RID suffix keeps every entry a normal unique key. |

## Consequences and trade-offs
- The tree stays schema-agnostic: it only sees bytes.
- VARCHAR keys are padded to their full length: an index on VARCHAR(200) has 209-byte keys and 15-entry
  leaves. Fine for the demo's sizes; prefix compression would be the next step.
- One encoding detail matters everywhere: strings must not contain 0x00 (validated on insert).
- int64 trees are byte-compatible with the old API (same capacities, 254 / 339 entries per node).

## How I would explain this in an interview
I turned every index key into bytes whose memcmp order equals the SQL order: a null flag, big-endian
integers with the sign bit flipped, zero-padded strings, then the row id so duplicates become unique
entries. The B+ tree then only compares bytes, and a UNIQUE index is just the same encoding with zeros
instead of the row id, so the tree's duplicate check enforces uniqueness. This is how InnoDB and
LevelDB-style stores order composite keys too.
