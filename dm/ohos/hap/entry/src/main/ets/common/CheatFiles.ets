/*
 * CheatFiles.ets - Atmosphère .txt cheat file helpers for sandbox <gameRoot>/cheats/.
 *
 * Used both in-game (CheatsSheet: import & hot-reload via dmhost.reloadCheats)
 * and before launch (LibraryPage / GameDetailSheet: manage .txt files per game).
 */

import { common } from '@kit.AbilityKit';
import { fileIo as fs, picker } from '@kit.CoreFileKit';

export function cheatsDirOf(gameRoot: string): string {
  return gameRoot + '/cheats';
}

export function listCheatFiles(gameRoot: string): string[] {
  const dir: string = cheatsDirOf(gameRoot);
  const out: string[] = [];
  try {
    const names: string[] = fs.listFileSync(dir);
    for (let i = 0; i < names.length; i++) {
      const n: string = names[i];
      if (n.toLowerCase().endsWith('.txt')) out.push(n);
    }
    out.sort();
  } catch (_e) {
    // cheats directory does not exist yet
  }
  return out;
}

function ensureDir(dir: string): void {
  try {
    if (!fs.accessSync(dir)) {
      fs.mkdirSync(dir, true);
    }
  } catch (_e) {
    try { fs.mkdirSync(dir, true); } catch (_e2) {}
  }
}

function extractBaseName(uri: string): string {
  let decoded: string = uri;
  try { decoded = decodeURIComponent(uri); } catch (_e) {}
  const slash: number = Math.max(decoded.lastIndexOf('/'), decoded.lastIndexOf('\\'));
  return slash >= 0 ? decoded.substring(slash + 1) : decoded;
}

/**
 * Open the system document picker to import an Atmosphère .txt cheat file into <gameRoot>/cheats/.
 * If the picked filename is not a 16-hex build ID and a valid buildId is known, saves as <buildId>.txt
 * so hle_cheats.c picks it up immediately on reload.
 * Returns the saved filename, or '' if the user cancelled.
 */
export async function importCheatToDir(
  ctx: common.Context,
  cheatsDir: string,
  buildId: string
): Promise<string> {
  const docPicker = new picker.DocumentViewPicker(ctx);
  const opts = new picker.DocumentSelectOptions();
  opts.maxSelectNumber = 1;
  opts.fileSuffixFilters = ['.txt'];
  const uris: string[] = await docPicker.select(opts);
  if (!uris || uris.length === 0) return '';

  const srcUri: string = uris[0];
  let base: string = extractBaseName(srcUri).trim();
  if (base.length === 0) base = 'cheats.txt';
  if (!base.toLowerCase().endsWith('.txt')) base += '.txt';

  const stem: string = base.substring(0, base.length - 4);
  const isHexBuild: boolean = /^[0-9A-Fa-f]{16}$/.test(stem);
  const cleanBuild: string = buildId.trim().toUpperCase();
  const targetName: string = (!isHexBuild && /^[0-9A-F]{16}$/.test(cleanBuild))
    ? `${cleanBuild}.txt`
    : (isHexBuild ? `${stem.toUpperCase()}.txt` : base);

  ensureDir(cheatsDir);
  const dstPath: string = `${cheatsDir}/${targetName}`;

  const src = fs.openSync(srcUri, fs.OpenMode.READ_ONLY);
  const dst = fs.openSync(dstPath, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
  try {
    const buf = new ArrayBuffer(65536);
    while (true) {
      const n: number = fs.readSync(src.fd, buf);
      if (n <= 0) break;
      fs.writeSync(dst.fd, buf, { length: n });
    }
  } finally {
    try { fs.closeSync(src); } catch (_e) {}
    try { fs.closeSync(dst); } catch (_e) {}
  }
  return targetName;
}

export async function importCheatWithPicker(
  ctx: common.Context,
  gameRoot: string,
  buildId: string
): Promise<string> {
  return importCheatToDir(ctx, cheatsDirOf(gameRoot), buildId);
}

export function deleteCheatFile(gameRoot: string, filename: string): boolean {
  try {
    fs.unlinkSync(`${cheatsDirOf(gameRoot)}/${filename}`);
    return true;
  } catch (_e) {
    return false;
  }
}
