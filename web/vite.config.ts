// Vite build for the dashboard (M8, ADR 0009).
//
// In development the dashboard runs on Vite's dev server (port 5173) and
// /api is proxied to a local minidb_server on port 8080, so the browser sees
// one origin. In production the API's address comes from VITE_API_URL
// (see src/lib/api.ts), and the server's CORS setting allows the dashboard.
import { defineConfig } from "vitest/config";
import react from "@vitejs/plugin-react";

export default defineConfig({
  plugins: [react()],
  server: {
    proxy: { "/api": { target: process.env.MINIDB_API ?? "http://localhost:8080", changeOrigin: true } },
  },
  test: {
    include: ["src/**/*.test.ts"],
  },
});
