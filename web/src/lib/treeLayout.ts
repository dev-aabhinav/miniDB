// Positions for the tree view (ADR 0010): d3-hierarchy computes x / y for each
// node, React draws the SVG. Pure functions, unit-tested.
//
// The server sends nodes breadth-first from the root, each internal node with
// its children's page ids, capped at max_nodes (docs/API.md). Children that
// were not sent (the snapshot was truncated) are counted per node so the view
// can say "+N more".

import { hierarchy, tree } from "d3-hierarchy";
import type { TreeNode, TreeSnapshot } from "./api";

export const NODE_W = 132;
export const NODE_H = 40;
const GAP_X = 14;
const GAP_Y = 56;

export interface PlacedNode {
  page: number;
  kind: "leaf" | "internal";
  level: number;
  x: number; // centre
  y: number; // top
  keys: string[];
  hiddenChildren: number; // children the snapshot did not include
}

export interface TreeLayout {
  nodes: PlacedNode[];
  links: { from: number; to: number }[]; // parent -> child (page ids)
  leafLinks: { from: number; to: number }[]; // leaf -> next leaf, both shown
  width: number;
  height: number;
}

interface Item {
  node: TreeNode;
  children: Item[];
}

export function layoutTree(snapshot: TreeSnapshot): TreeLayout {
  const empty: TreeLayout = { nodes: [], links: [], leafLinks: [], width: 0, height: 0 };
  if (snapshot.nodes.length === 0) return empty;
  const byPage = new Map<number, TreeNode>(snapshot.nodes.map((n) => [n.page, n]));
  const hidden = new Map<number, number>();
  const seen = new Set<number>();
  // Build the nested structure d3 wants. `seen` guards against a page showing
  // up twice: the snapshot is read page by page while writers may be
  // splitting nodes, so a moved child could be listed under two parents.
  const build = (n: TreeNode): Item => {
    seen.add(n.page);
    const children: Item[] = [];
    let missing = 0;
    for (const c of n.children ?? []) {
      const child = byPage.get(c);
      if (child && !seen.has(c)) children.push(build(child));
      else if (!child) missing += 1;
    }
    hidden.set(n.page, missing);
    return { node: n, children };
  };
  const root = hierarchy(build(snapshot.nodes[0]), (d) => d.children);
  tree<Item>().nodeSize([NODE_W + GAP_X, NODE_H + GAP_Y])(root);

  let minX = Infinity;
  let maxX = -Infinity;
  let maxY = 0;
  root.each((d) => {
    minX = Math.min(minX, d.x ?? 0);
    maxX = Math.max(maxX, d.x ?? 0);
    maxY = Math.max(maxY, d.y ?? 0);
  });
  const shift = -minX + NODE_W / 2 + 8;
  const nodes: PlacedNode[] = [];
  const links: { from: number; to: number }[] = [];
  root.each((d) => {
    nodes.push({
      page: d.data.node.page,
      kind: d.data.node.kind,
      level: d.depth,
      x: (d.x ?? 0) + shift,
      y: (d.y ?? 0) + 8,
      keys: d.data.node.keys,
      hiddenChildren: hidden.get(d.data.node.page) ?? 0,
    });
    if (d.parent) links.push({ from: d.parent.data.node.page, to: d.data.node.page });
  });
  const shown = new Set(nodes.map((n) => n.page));
  const leafLinks = nodes
    .filter((n) => n.kind === "leaf")
    .map((n) => ({ from: n.page, to: byPage.get(n.page)?.next ?? -1 }))
    .filter((l) => shown.has(l.to));
  return { nodes, links, leafLinks, width: maxX - minX + NODE_W + 16, height: maxY + NODE_H + 16 };
}

// "1 · 2 · 3 … 162" for a node's keys: a node holds up to ~190 keys, far too
// many to draw, so show the first few and the last.
export function summarizeKeys(keys: string[], first = 3): string {
  if (keys.length === 0) return "(empty)";
  if (keys.length <= first + 1) return keys.join(" · ");
  return `${keys.slice(0, first).join(" · ")} … ${keys[keys.length - 1]}`;
}
