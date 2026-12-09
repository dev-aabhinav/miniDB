import { describe, expect, it } from "vitest";
import { fmtBytes, fmtInt, fmtPct, fmtRate, fmtUs } from "./format";
import { caretFor } from "../tabs/Console";
import { describe as describeEvent } from "../components/EventFeed";

describe("formatting", () => {
  it("formats numbers for people", () => {
    expect(fmtInt(1234567.4)).toBe("1,234,567");
    expect(fmtBytes(512)).toBe("512 B");
    expect(fmtBytes(1589389864)).toBe("1.5 GB");
    expect(fmtBytes(11186176)).toBe("11 MB");
    expect(fmtUs(87.4)).toBe("87 µs");
    expect(fmtUs(1540)).toBe("1.54 ms");
    expect(fmtUs(25300)).toBe("25.3 ms");
    expect(fmtPct(0.9876)).toBe("98.8%");
    expect(fmtPct(null)).toBe("–");
    expect(fmtRate(2.25)).toBe("2.3/s");
    expect(fmtRate(15300)).toBe("15.3k/s");
  });
});

describe("caretFor", () => {
  it("points at the error's column on its line", () => {
    expect(caretFor("SELECT *\nFROM x WHER y", 2, 8)).toBe("FROM x WHER y\n       ^");
    expect(caretFor("SELECT", undefined, undefined)).toBeNull();
    expect(caretFor("SELECT", 5, 1)).toBeNull();
  });
});

describe("event descriptions", () => {
  it("says what happened in words", () => {
    expect(describeEvent([1, 0, "split", 703, 2061, "leaf"])).toBe("leaf page 703 split, new page 2061");
    expect(describeEvent([2, 0, "query", 1540, 1, "SELECT"])).toBe("SELECT ran in 1.54 ms");
    expect(describeEvent([3, 0, "deadlock", 17, 0, ""])).toBe("deadlock: txn 17 chosen as victim");
  });
});
