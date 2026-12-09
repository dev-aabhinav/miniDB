import { describe, expect, it } from "vitest";
import type { TreeSnapshot } from "./api";
import { layoutTree, NODE_W, summarizeKeys } from "./treeLayout";

const snap = (nodes: TreeSnapshot["nodes"], truncated = false): TreeSnapshot => ({
  index: "t_k", columns: "k", key_size: 17, leaf_max: 162, internal_max: 193, nodes, truncated, height: 2,
});

describe("layoutTree", () => {
  it("places children below their parent and links leaves left to right", () => {
    const l = layoutTree(snap([
      { page: 10, level: 0, kind: "internal", keys: ["5"], children: [11, 12] },
      { page: 11, level: 1, kind: "leaf", keys: ["1", "2"], next: 12 },
      { page: 12, level: 1, kind: "leaf", keys: ["5", "6"], next: -1 },
    ]));
    const at = new Map(l.nodes.map((n) => [n.page, n]));
    expect(at.get(11)!.y).toBeGreaterThan(at.get(10)!.y);
    expect(at.get(11)!.x).toBeLessThan(at.get(12)!.x);
    expect(at.get(12)!.x - at.get(11)!.x).toBeGreaterThanOrEqual(NODE_W);   // no overlap
    expect(l.links).toEqual([{ from: 10, to: 11 }, { from: 10, to: 12 }]);
    expect(l.leafLinks).toEqual([{ from: 11, to: 12 }]);
    expect(Math.min(...l.nodes.map((n) => n.x - NODE_W / 2))).toBeGreaterThanOrEqual(0);   // inside the SVG
  });
  it("counts children the snapshot did not include", () => {
    const l = layoutTree(snap([
      { page: 1, level: 0, kind: "internal", keys: ["5", "9"], children: [2, 3, 4] },
      { page: 2, level: 1, kind: "leaf", keys: ["1"], next: 3 },
    ], true));
    expect(l.nodes.find((n) => n.page === 1)!.hiddenChildren).toBe(2);
    expect(l.leafLinks).toEqual([]);   // page 3 is not shown
  });
  it("draws a page listed under two parents only once", () => {
    // A writer split a node between two page reads.
    const l = layoutTree(snap([
      { page: 1, level: 0, kind: "internal", keys: ["5"], children: [2, 3] },
      { page: 2, level: 1, kind: "internal", keys: ["2"], children: [4] },
      { page: 3, level: 1, kind: "internal", keys: ["7"], children: [4] },
      { page: 4, level: 2, kind: "leaf", keys: ["1"], next: -1 },
    ]));
    expect(l.nodes.filter((n) => n.page === 4).length).toBe(1);
  });
  it("handles an empty snapshot", () => {
    expect(layoutTree(snap([])).nodes).toEqual([]);
  });
});

describe("summarizeKeys", () => {
  it("shows the first keys and the last", () => {
    expect(summarizeKeys([])).toBe("(empty)");
    expect(summarizeKeys(["1", "2"])).toBe("1 · 2");
    expect(summarizeKeys(["1", "2", "3", "4"], 3)).toBe("1 · 2 · 3 · 4");
    expect(summarizeKeys(["1", "2", "3", "4", "5"], 2)).toBe("1 · 2 … 5");
  });
});
