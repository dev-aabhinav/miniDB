// minidb_sql: a small interactive SQL shell (M6).
//
//   ./build/minidb_sql mydb                   interactive; statements end with ';'
//   ./build/minidb_sql mydb -c "SELECT 1 ..."  run one script and exit
//   ./build/minidb_sql mydb < script.sql        run a script from stdin
//
// Opens (or creates) the database files mydb.db / mydb.wal / mydb.master.

#include <unistd.h>

#include <cstdio>
#include <iostream>
#include <string>

#include "minidb/database.h"
#include "minidb/sql/session.h"

using namespace minidb;

namespace {

void Print(const sql::QueryResult& r) {
    std::cout << r.Format();
    if (r.ok) std::printf("Time: %.3f ms\n", r.elapsed_ms);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <database prefix> [-c \"SQL\"]\n", argv[0]);
        return 2;
    }
    Database db(argv[1]);
    sql::Session session(&db);

    if (argc >= 4 && std::string(argv[2]) == "-c") {
        bool ok = true;
        for (const auto& r : session.ExecuteScript(argv[3])) {
            Print(r);
            ok = ok && r.ok;
        }
        return ok ? 0 : 1;
    }

    bool interactive = ::isatty(STDIN_FILENO);
    if (interactive) std::cout << "miniDB SQL shell. End statements with ';'. Ctrl-D to quit.\n";
    std::string buffer, line;
    while (true) {
        if (interactive) std::cout << (buffer.empty() ? "minidb> " : "     -> ") << std::flush;
        if (!std::getline(std::cin, line)) break;
        buffer += line + "\n";
        // Run once the input so far ends with ';' (ignoring trailing spaces).
        std::size_t end = buffer.find_last_not_of(" \t\r\n");
        if (end == std::string::npos || buffer[end] != ';') continue;
        for (const auto& r : session.ExecuteScript(buffer)) Print(r);
        buffer.clear();
    }
    if (buffer.find_first_not_of(" \t\r\n") != std::string::npos) {
        for (const auto& r : session.ExecuteScript(buffer)) Print(r);
    }
    return 0;
}
