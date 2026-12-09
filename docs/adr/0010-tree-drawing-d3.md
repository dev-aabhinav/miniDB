# 0010: Draw the B+ tree with D3 layout + React-rendered SVG

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M0 (implemented in M8)

## Context
The tree visualizer draws a live B+ tree (nodes with several keys, parent-child edges, the leaf
sibling chain) and animates splits, merges and the search path, with a speed slider.

## Decision
Use `d3-hierarchy` to compute node positions and render the SVG with React; animate with CSS
transitions. The server sends a bounded snapshot (top levels plus the nodes around the change).

## Alternatives considered
| Option | Why rejected |
|---|---|
| Hand-written SVG layout | Doable, but tidy-tree layout is a solved problem; reimplementing it is not database learning. |
| Cytoscape.js | General graph library; tree layouts and wide multi-key nodes need plugins and fighting defaults. |
| Canvas | Faster for huge drawings, but loses DOM events and accessibility; our trees are small by design. |
| Full D3 (D3 also owns the DOM) | Two libraries fighting over the DOM; using only the layout keeps React in charge. |

## Consequences and trade-offs
- Snapshots must be capped (a 1M-key tree has thousands of nodes); the API returns a window.

## How I would explain this in an interview
I let D3 do the maths of laying out the tree and let React draw the SVG, so only one library touches
the DOM. Because a real tree is too big to draw, the server sends a bounded window around the
node that changed.

## Outcome (M8)
`d3-hierarchy` computes positions, React draws SVG. The server sends a breadth-first snapshot capped at
`max_nodes` (not "the nodes around a change"): simpler, and enough with zoom and scrolling to the focused page.
Animation is the search path (`GET /api/tree/path`), stepped at a chosen speed, plus outlines on pages a split or
merge just changed; nodes do not glide to new positions after a split (the tree is redrawn).
