// Number formatting for the dashboard (pure, unit-tested).

export function fmtInt(n: number): string {
  return Math.round(n).toLocaleString("en-US");
}

export function fmtBytes(n: number): string {
  if (n < 1024) return `${Math.round(n)} B`;
  const units = ["KB", "MB", "GB", "TB"];
  let v = n / 1024;
  let i = 0;
  while (v >= 1024 && i < units.length - 1) {
    v /= 1024;
    i += 1;
  }
  return `${v < 10 ? v.toFixed(1) : Math.round(v)} ${units[i]}`;
}

// Microseconds as µs below 1 ms, else ms.
export function fmtUs(us: number): string {
  if (us < 1000) return `${Math.round(us)} µs`;
  return `${(us / 1000).toFixed(us < 10_000 ? 2 : 1)} ms`;
}

export function fmtPct(fraction: number | null): string {
  return fraction === null ? "–" : `${(fraction * 100).toFixed(1)}%`;
}

export function fmtRate(perS: number): string {
  if (perS >= 1000) return `${(perS / 1000).toFixed(1)}k/s`;
  return `${perS < 10 ? perS.toFixed(1) : Math.round(perS)}/s`;
}
