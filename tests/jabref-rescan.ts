// The bibliography scan must survive JabRef being unreachable: the page used to
// stay marked as scanned, so its dots never appeared after JabRef came up.
//
// A fake JabRef drops the first connections without an answer, then reports a
// match in another open library; the olive dot has to appear by itself.

import { mkdirSync, rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { assemblePdf, pollUntil, runStandalone, tmpPath } from "./util";
import { captureWindowPixels } from "./winapi";
import { findCanvas, killAndWait, launchControlled } from "./win-automation";

const kOutageMs = 1500;
const kRetryTimeoutMs = 30_000;

function makePdf(): string {
  const content = "BT /F1 12 Tf 150 600 Td ([1] A. Author, A title to look up, Some Journal, 2020.) Tj ET";
  return assemblePdf([
    "<< /Type /Catalog /Pages 2 0 R >>",
    "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>",
    "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
    `<< /Length ${content.length} >>\nstream\n${content}\nendstream`,
  ]);
}

// the RelatedMatch dot color, 0xAAAA00
function hasOliveDot(canvas: number): boolean {
  const cap = captureWindowPixels(canvas);
  if (!cap) {
    return false;
  }
  for (let i = 0; i < cap.data.length; i += 4) {
    const [b, g, r] = [cap.data[i]!, cap.data[i + 1]!, cap.data[i + 2]!];
    if (Math.abs(r - 0xaa) <= 12 && Math.abs(g - 0xaa) <= 12 && b <= 24) {
      return true;
    }
  }
  return false;
}

export async function testit(): Promise<void> {
  const dir = tmpPath("jabref-rescan");
  rmSync(dir, { recursive: true, force: true });
  mkdirSync(dir, { recursive: true });
  const pdf = join(dir, "doc.pdf");
  writeFileSync(pdf, makePdf(), "latin1");
  writeFileSync(
    join(dir, "SumatraPDF-settings.txt"),
    ["UiLanguage = en", "CheckForUpdates = false", "RestoreSession = false", "CitationHoverDelay = 100", ""].join("\n"),
  );

  let firstRequestAt = 0;
  const body = '{"matches":[{"libraryId":"x","entryId":"y"}],"matchScope":"other"}';
  const response = `HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ${body.length}\r\nConnection: close\r\n\r\n${body}`;
  const server = Bun.listen({
    hostname: "127.0.0.1",
    port: 0,
    socket: {
      data(socket) {
        firstRequestAt ||= Date.now();
        if (Date.now() - firstRequestAt >= kOutageMs) {
          socket.write(response);
        }
        socket.end();
      },
    },
  });

  const { proc, client, frame } = await launchControlled(["-appdata", dir, pdf], {
    env: { SUMATRA_JABREF_PORT: String(server.port) },
  });
  try {
    await client.waitForRenderIdle();
    await client.setNotificationsEnabled(false);
    await pollUntil(
      async () => firstRequestAt,
      (at) => at > 0,
      { error: () => "jabref-rescan: the bibliography was not looked up" },
    );
    const canvas = findCanvas(frame);
    await pollUntil(
      async () => hasOliveDot(canvas),
      (dot) => dot,
      { timeoutMs: kRetryTimeoutMs, error: () => "jabref-rescan: no dot after JabRef came back" },
    );
  } finally {
    client.close();
    await killAndWait(proc);
    server.stop(true);
  }
}

if (import.meta.main) {
  await runStandalone(testit);
}
