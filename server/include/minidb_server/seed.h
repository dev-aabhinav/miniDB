#pragma once

// The shared demo data (M7): tables every visitor can read.
//
//   users    (id, name, city, age)               10,000 rows   UNIQUE (id), (city, age)
//   orders   (id, user_id, amount, status)       50,000 rows   UNIQUE (id), (user_id), (status)
//   products (id, name, price)                      200 rows   UNIQUE (id)
//
// Generated deterministically (fixed seed), so every deployment has the
// same data and documented example queries give the same answers.
// Created only if not complete yet (the data survives restarts); a seed
// interrupted by a crash is dropped and redone.

#include "minidb/database.h"

namespace minidb {
namespace server {

// Returns true if it created the tables (false: they were already there).
bool SeedSharedData(Database* db, int users = 10000, int orders = 50000);

}  // namespace server
}  // namespace minidb
