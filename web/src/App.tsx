// The dashboard shell: header with live numbers, tabs, and the live event
// feed beside every tab. The current tab lives in the URL hash (#tree), so a
// tab can be linked to and the browser's back button works.

import { lazy, Suspense, useEffect, useState } from "react";
import { setOnNewSession } from "./lib/api";
import Header from "./components/Header";
import EventFeed from "./components/EventFeed";
import ConsoleTab from "./tabs/Console";

// The chart library is large; tabs other than the console load on first use.
const TreeTab = lazy(() => import("./tabs/Tree"));
const BufferPoolTab = lazy(() => import("./tabs/BufferPool"));
const CrashLabTab = lazy(() => import("./tabs/CrashLab"));
const PerformanceTab = lazy(() => import("./tabs/Performance"));

const TABS = [
  { id: "console", label: "Query console", view: ConsoleTab },
  { id: "tree", label: "B+ tree", view: TreeTab },
  { id: "pool", label: "Buffer pool & log", view: BufferPoolTab },
  { id: "crash", label: "Crash lab", view: CrashLabTab },
  { id: "perf", label: "Performance", view: PerformanceTab },
] as const;

type TabId = (typeof TABS)[number]["id"];

function tabFromHash(): TabId {
  const h = window.location.hash.slice(1);
  return (TABS.find((t) => t.id === h)?.id ?? "console") as TabId;
}

export default function App() {
  const [tab, setTab] = useState<TabId>(tabFromHash);
  const [notice, setNotice] = useState<string | null>(null);

  useEffect(() => {
    const onHash = () => setTab(tabFromHash());
    window.addEventListener("hashchange", onHash);
    return () => window.removeEventListener("hashchange", onHash);
  }, []);

  useEffect(() => {
    let first = true;
    setOnNewSession(() => {
      // The first session is expected; a later one means the old one expired
      // (30 idle minutes, or the server restarted) and its tables are gone.
      if (!first) setNotice("Your session had expired, so a new one was started. Tables you created earlier are gone.");
      first = false;
    });
  }, []);

  const View = TABS.find((t) => t.id === tab)!.view;
  return (
    <div className="app">
      <Header />
      <nav className="tabs" role="tablist" aria-label="Views">
        {TABS.map((t) => (
          <button
            key={t.id}
            role="tab"
            aria-selected={t.id === tab}
            onClick={() => {
              window.location.hash = t.id;
            }}
          >
            {t.label}
          </button>
        ))}
      </nav>
      <div className="main">
        <main role="tabpanel" aria-label={TABS.find((t) => t.id === tab)!.label}>
          {notice && (
            <div className="panel row">
              <span>{notice}</span>
              <span className="spacer" />
              <button onClick={() => setNotice(null)}>Dismiss</button>
            </div>
          )}
          <Suspense fallback={<p className="muted">Loading…</p>}>
            <View />
          </Suspense>
        </main>
        <EventFeed />
      </div>
    </div>
  );
}
