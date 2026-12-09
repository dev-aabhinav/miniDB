# 0013: Frontend hosting on Vercel

- **Status:** Accepted (Hobby plan is free for personal, non-commercial use; re-checked at M10)
- **Date:** 2026-12-08
- **Milestone:** M0 (deployed in M10)

## Context
The dashboard is static files after `vite build`. It needs HTTPS, a public URL, and preview builds
are a nice extra. It is a personal, non-commercial portfolio project.

## Decision
Vercel Hobby plan, connected to the repo, building `web/`. The API base URL comes from an
environment variable (`VITE_API_URL`).

## Alternatives considered
| Option | Why rejected |
|---|---|
| Netlify | Equivalent for static sites; Vercel's Vite and monorepo-subfolder setup is slightly simpler. Equal fallback. |
| GitHub Pages | Free, but no per-branch preview deploys and environment variables need a custom Actions build. |
| Cloudflare Pages | Excellent CDN and free tier; fine fallback. Chose Vercel for familiarity in interviews. |
| Serve the frontend from the C++ server | One host, but every frontend change would need a backend redeploy, and no CDN. |

## Consequences and trade-offs
- Frontend and backend are on different origins, so the API must send CORS headers for the Vercel
  domain only (M7).
- Hobby plan pauses features when limits are exceeded; fine for a demo.

## How I would explain this in an interview
The dashboard is static, so I put it on a CDN-backed static host with free HTTPS and kept the stateful
engine on a separate container host. The price of two origins is CORS, which I restrict to the
frontend's domain.

## Outcome (M10)
`web/vercel.json` sets the build (`npm ci`, `npm run build`, `dist/`), long caching for hashed assets and a few security
headers; the project's Root Directory is `web`, and `VITE_API_URL` is set in the Vercel project. The Hobby plan is free
and limited to personal, non-commercial use (Vercel's docs, checked 2026-12-09), which fits this portfolio project.
