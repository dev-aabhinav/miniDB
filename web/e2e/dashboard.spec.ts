// The dashboard end to end: every tab against a real server.
import { expect, test } from "@playwright/test";

test("the console runs SQL and shows rows, plans and errors", async ({ page }) => {
  await page.goto("/#console");
  await expect(page.getByText("live", { exact: true })).toBeVisible();
  await expect(page.locator(".schema summary", { hasText: "users" })).toBeVisible();

  const editor = page.getByLabel("SQL statement");
  await editor.fill("SELECT id, name FROM users WHERE id = 42");
  await page.getByRole("button", { name: "Run" }).click();
  await expect(page.getByText("SELECT 1")).toBeVisible();
  await expect(page.locator("table.data td").first()).toHaveText("42");

  await editor.fill("EXPLAIN SELECT name FROM users WHERE city = 'pune' AND age = 30");
  await editor.press("Control+Enter");
  await expect(page.locator("pre.plan")).toContainText("IndexScan users_city_age");

  await editor.fill("SELECT name FROM users WHER id = 1");
  await page.getByRole("button", { name: "Run" }).click();
  await expect(page.locator("p.error")).toContainText("line 1, column");
  await expect(page.locator("pre.caret")).toContainText("^");

  // A table of your own, and a transaction across two runs.
  await editor.fill("CREATE TABLE notes (id INTEGER NOT NULL, body VARCHAR(40))");
  await page.getByRole("button", { name: "Run" }).click();
  await expect(page.locator(".schema summary", { hasText: "notes" })).toBeVisible();
  await editor.fill("BEGIN");
  await page.getByRole("button", { name: "Run" }).click();
  await expect(page.getByText("inside a transaction")).toBeVisible();
  await editor.fill("ROLLBACK");
  await page.getByRole("button", { name: "Run" }).click();
  await expect(page.getByText("inside a transaction")).toHaveCount(0);
});

test("the tree view searches and grows a demo index live", async ({ page }) => {
  await page.goto("/#tree");
  await expect(page.locator("g.tree-node").first()).toBeVisible();
  await page.getByLabel("Search for").fill("4242");
  await page.getByRole("button", { name: "Search", exact: true }).click();
  await expect(page.getByText(/Search for 4242: 2 pages read .* found in the leaf\./)).toBeVisible({ timeout: 10_000 });

  await page.getByRole("button", { name: /Make a demo index/ }).click();
  await expect(page.getByRole("button", { name: "Insert 200 keys" })).toBeVisible();
  await page.getByRole("button", { name: "Insert 200 keys" }).click();
  // 200 keys do not fit one leaf (162): the leaf splits and a root appears.
  await expect(page.getByText(/height 2/)).toBeVisible();
  await expect(page.locator("g.tree-node.internal")).toHaveCount(1);
  await expect(page.locator(".feed").getByText(/tree grew a level/)).toBeVisible();
});

test("the buffer pool shows every frame and the log tail", async ({ page }) => {
  await page.goto("/#pool");
  await expect(page.locator(".frames .frame")).toHaveCount(1024);
  await expect(page.locator(".wal div").first()).toContainText("LSN");
});

test("the crash lab kills, recovers and verifies", async ({ page }) => {
  await page.goto("/#crash");
  await page.getByRole("button", { name: "Crash it" }).click();
  await expect(page.getByText(/Verified: total 20,000/)).toBeVisible({ timeout: 30_000 });
  await expect(page.locator(".log")).toContainText("SIGKILL sent (killed)");
});

test("the load test measures throughput and latency", async ({ page }) => {
  await page.goto("/#perf");
  await page.getByRole("button", { name: "Start load test" }).click();
  await expect(page.getByText("median latency")).toBeVisible({ timeout: 20_000 });
  await page.getByText("Show the numbers").click();
  await expect(page.locator("details table.data tbody tr")).toHaveCount(20);
  // The saved benchmark chart is there with its source link.
  await expect(page.getByRole("link", { name: "Raw results" })).toHaveAttribute("href", /flooding_2026-11-22\.md$/);
});
