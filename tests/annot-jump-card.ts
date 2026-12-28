// Next Annotation / Previous Annotation open the comment card of the
// annotation they go to, as hovering does, but the card stays. It leaves the
// focus in the document. An annotation without a comment gets no card.
//
// Run: bun tests/annot-jump-card.ts [--no-build] [-ng]

import { writeFileSync } from "node:fs";
import { ControlCommand, type ControlClient } from "./control.ts";
import { assemblePdf, pollUntil, runStandalone, SLOW_BUILD_FACTOR, tmpPath } from "./util.ts";
import {
  findTopWindow,
  getFocusedHwnd,
  getRootWindow,
  postMessage,
  sleep,
  VK_ESCAPE,
  WM_KEYDOWN,
  WM_KEYUP,
} from "./winapi.ts";
import { killAndWait, launchControlled } from "./win-automation.ts";

const kWaitMs = 5_000 * SLOW_BUILD_FACTOR;
// longer than a hover card outlives the pointer
const kHoverGoneMs = 800;

const kNext = "CmdGoToNextAnnotation";
const kPrev = "CmdGoToPrevAnnotation";

// "low" is below the window at this test's zoom
const kAnnots = [
  { y: 700, comment: "top" },
  { y: 600, comment: "" },
  { y: 40, comment: "low" },
];

function makePdf(): string {
  const refs = kAnnots.map((_, i) => `${4 + i} 0 R`).join(" ");
  return assemblePdf([
    "<< /Type /Catalog /Pages 2 0 R >>",
    "<< /Type /Pages /Count 1 /Kids [3 0 R] >>",
    `<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Annots [${refs}] >>`,
    ...kAnnots.map(
      (a) =>
        `<< /Type /Annot /Subtype /Square /P 3 0 R /Rect [72 ${a.y} 172 ${a.y + 30}] /C [1 0 0] /Contents (${a.comment}) >>`,
    ),
  ]);
}

async function invoke(client: ControlClient, cmd: string): Promise<void> {
  await client.request(ControlCommand.TestInvokeCommand, [cmd]);
}

async function cardState(client: ControlClient): Promise<string> {
  return String((await client.request(ControlCommand.TestCommentHover, ["state", ""]))[1] ?? "");
}

async function waitCard(client: ControlClient, re: RegExp, why: string): Promise<void> {
  await pollUntil(
    () => cardState(client),
    (s) => re.test(s),
    { timeoutMs: kWaitMs, error: (s) => `annot-jump-card: ${why}: ${s}` },
  );
}

export async function testit(): Promise<void> {
  const pdf = tmpPath("annot-jump-card.pdf");
  writeFileSync(pdf, makePdf(), "latin1");
  const { proc, client, frame } = await launchControlled(["-view", "single page", "-zoom", "300%", pdf]);
  try {
    await client.waitForRenderIdle();
    await client.setNotificationsEnabled(false);

    await invoke(client, kNext);
    await waitCard(client, /shown=1 hover=0 .*contents=top/, "no card after Next Annotation");
    await sleep(kHoverGoneMs);
    await waitCard(client, /shown=1 .*contents=top/, "the card did not stay");
    const card = findTopWindow(proc.pid!, "SumatraAnnotTextPopup");
    if (card && getRootWindow(getFocusedHwnd(frame)) === card) {
      throw new Error("annot-jump-card: the card took the focus");
    }

    await invoke(client, kNext);
    await waitCard(client, /shown=0/, "a card for an annotation without a comment");

    await invoke(client, kNext);
    await waitCard(client, /shown=1 .*contents=low/, "no card for an annotation below the window");

    postMessage(frame, WM_KEYDOWN, VK_ESCAPE, 0);
    postMessage(frame, WM_KEYUP, VK_ESCAPE, 0);
    await waitCard(client, /shown=0/, "Esc did not close the card");

    // Esc kept the selection; two quick presses show only the last card
    await invoke(client, kPrev);
    await invoke(client, kPrev);
    await waitCard(client, /shown=1 .*contents=top/, "no card after two quick presses");

    // Edit PDF: the property row is not shown on a jump, so the card is
    await invoke(client, "CmdToggleEditPDF");
    await invoke(client, kPrev);
    await waitCard(client, /shown=1 .*editPdf=1 .*contents=low/, "no card in Edit PDF");
  } finally {
    client.close();
    await killAndWait(proc);
  }
  console.log("annot-jump-card: OK");
}

if (import.meta.main) {
  await runStandalone(testit);
}
