# server/

The HTTP API (M7): the engine and a JSON API in one process (`minidb_server`), plus the crash lab's
worker program (`minidb_crashlab`). Endpoints: [docs/API.md](../docs/API.md).

```bash
./build/minidb_server --data data --port 8080            # creates the shared demo tables on first start
curl -s -X POST localhost:8080/api/session               # -> {"token": "..."}
curl -s -X POST -H "X-Visitor-Token: <token>" --data "SELECT COUNT(*) FROM users" localhost:8080/api/query
```

| File | What it is |
|---|---|
| `src/main.cpp` | Startup (recovery, seeding, visitors, crash lab), signal handling, shutdown |
| `src/api.cpp` | Routes, CORS, limits, JSON responses, the Server-Sent Events stream |
| `src/visitors.cpp` | Visitor tokens, per-visitor SQL sessions and namespaces, rate limits, idle sweep |
| `src/crash_lab.cpp` | Starts, kills (SIGKILL) and recovers the worker; keeps the run's log |
| `src/crashlab_worker.cpp` | The worker: bank transfers until killed; recovery + verification |
| `src/seed.cpp` | The shared demo tables (deterministic) |
| `src/json.cpp` | A small JSON writer |
| `tests/server_test.cpp` | The API end to end on a local port, including a real crash-lab run |
