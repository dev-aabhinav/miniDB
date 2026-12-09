// End-to-end tests (M8): the real dashboard against a real minidb_server.
// Playwright starts both: the server (built by CMake, fresh data directory,
// port 18180) and Vite's dev server (port 5174) proxying /api to it.
//
//   npm run e2e                       # expects ../build/minidb_server
//   MINIDB_SERVER_BIN=/path npm run e2e
import { defineConfig, devices } from "@playwright/test";

const server = process.env.MINIDB_SERVER_BIN ?? "../build/minidb_server";
const data = process.env.MINIDB_E2E_DATA ?? "../build/e2e-data";

export default defineConfig({
  testDir: "e2e",
  timeout: 60_000,
  retries: 0,
  workers: 1, // one shared server, and the crash lab / load test run one at a time
  use: { baseURL: "http://localhost:5174", trace: "off" },
  projects: [{ name: "chromium", use: { ...devices["Desktop Chrome"] } }],
  webServer: [
    {
      command: `rm -rf ${data} && mkdir -p ${data} && ${server} --data ${data} --port 18180`,
      url: "http://localhost:18180/api/health",
      timeout: 120_000, // the first start creates the shared tables
      reuseExistingServer: false,
    },
    {
      command: "npx vite --port 5174 --strictPort",
      url: "http://localhost:5174",
      env: { MINIDB_API: "http://localhost:18180" },
      timeout: 60_000,
      reuseExistingServer: false,
    },
  ],
});
