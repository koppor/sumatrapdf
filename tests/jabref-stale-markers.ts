// Persisted JabRef marker dots carry absolute page+rect positions. After the
// document is recompiled (Overleaf, latexmk) those positions point at
// arbitrary text, so loading drops them unless the marker file's stamp
// matches the document's mtime+size. The entry hashes are still fed to the
// known-entries cache either way.
//
// Verifies both directions by counting olive marker pixels on the canvas:
// a marker file without a matching stamp paints nothing; the same file with
// the current stamp paints the dot.

import { mkdirSync, rmSync, statSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { assemblePdf, runStandalone, tmpPath } from "./util";
import { captureWindowPixels, sleep } from "./winapi";
import { findCanvas, killAndWait, launchControlled, waitForFrame } from "./win-automation";

// FNV-1a 64-bit, as RefHoverHashEntryText hashes the lowercased document path
// to name the marker file.
function fnv1a(s: string): bigint {
  let h = 14695981039346656037n;
  for (const b of Buffer.from(s, "utf8")) {
    h = ((h ^ BigInt(b)) * 1099511628211n) & 0xffffffffffffffffn;
  }
  return h;
}

function makePdf(): string {
  const content = "BT /F1 12 Tf 200 600 Td (A bibliography entry to mark) Tj ET";
  return assemblePdf([
    "<< /Type /Catalog /Pages 2 0 R >>",
    "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>",
    "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
    `<< /Length ${content.length} >>\nstream\n${content}\nendstream`,
  ]);
}

function docStampLine(pdf: string): string {
  const st = statSync(pdf, { bigint: true });
  const ft = st.mtimeNs / 100n + 116444736000000000n;
  return `doc ${ft >> 32n} ${ft & 0xffffffffn} ${st.size >> 32n} ${st.size & 0xffffffffn}\n`;
}

function oliveCount(cap: { w: number; h: number; data: Uint8Array }): number {
  let n = 0;
  for (let i = 0; i < cap.data.length; i += 4) {
    const b = cap.data[i]!;
    const g = cap.data[i + 1]!;
    const r = cap.data[i + 2]!;
    // the RelatedMatch dot color, 0xAAAA00
    if (Math.abs(r - 0xaa) <= 12 && Math.abs(g - 0xaa) <= 12 && b <= 24) {
      n++;
    }
  }
  return n;
}

// One marker: olive dot at the "entry" on page 1, PDF coords y-down 186..210.
const MARKER_ROW = "1 195.00 186.00 180.00 24.00 1 2 5\n";

async function oliveAfterLaunch(dir: string, pdf: string): Promise<number> {
  const { proc, client } = await launchControlled(["-appdata", dir, pdf], {});
  try {
    await client.waitForRenderIdle();
    await client.setNotificationsEnabled(false);
    await sleep(1500); // first paint loads the markers, then repaints
    const frame = await waitForFrame(proc.pid!);
    const canvas = findCanvas(frame);
    const cap = canvas ? captureWindowPixels(canvas) : null;
    if (!cap) {
      throw new Error("jabref-stale-markers: could not capture the canvas");
    }
    return oliveCount(cap);
  } finally {
    client.close();
    await killAndWait(proc);
  }
}

export async function testit(): Promise<void> {
  const dir = tmpPath("jabref-stale-markers");
  rmSync(dir, { recursive: true, force: true });
  mkdirSync(join(dir, "jabrefPushed"), { recursive: true });
  const pdf = join(dir, "doc.pdf");
  writeFileSync(pdf, makePdf(), "latin1");
  writeFileSync(
    join(dir, "SumatraPDF-settings.txt"),
    ["UiLanguage = en", "CheckForUpdates = false", "RestoreSession = false", "CitationHoverDelay = 100", ""].join("\n"),
  );
  const h = fnv1a(pdf.toLowerCase());
  const markerPath = join(dir, "jabrefPushed", `${h >> 32n}-${h & 0xffffffffn}.txt`);

  // stale: no stamp header (pre-stamp file, or the document was recompiled)
  writeFileSync(markerPath, MARKER_ROW);
  const nStale = await oliveAfterLaunch(dir, pdf);
  if (nStale !== 0) {
    throw new Error(`jabref-stale-markers: stale positions painted (${nStale} olive px)`);
  }

  // same positions with the document's current stamp: the dot must paint
  writeFileSync(markerPath, docStampLine(pdf) + MARKER_ROW);
  const nFresh = await oliveAfterLaunch(dir, pdf);
  if (nFresh === 0) {
    throw new Error("jabref-stale-markers: stamped marker did not paint");
  }
  console.log(`jabref-stale-markers: OK (stale=0, stamped=${nFresh} olive px)`);
}

if (import.meta.main) {
  await runStandalone(testit);
}
