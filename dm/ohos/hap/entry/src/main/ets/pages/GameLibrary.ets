/*
 * GameLibrary.ets - the installed-games view (P2.1 step 4, P2.2 skeleton).
 *
 * Each imported pack lives in its own directory under <filesDir>/games/<title-id>/, holding the unpacked tree
 * (RomFS/, mods/, aoc/, shaders.dmsv, env.txt, nx2a-data.json) and a .stamp recording which pack it came from.
 * The native layer takes the directory as its root, so it does not care how many games exist or what they are
 * called: the library is a pure ArkTS concern.
 *
 * This module only reads and removes; the import itself stays in PackImport (the picker path and the loopback
 * path both feed it).
 */

import { fileIo as fs, fileUri } from '@kit.CoreFileKit';
import { util } from '@kit.ArkTS';
import { deviceInfo } from '@kit.BasicServicesKit';
import dmhost from 'libdmhost.so';
import { PerfRecord, readPerf, bestFor } from './GamePerf';

/**
 * This device's model, so a game measured on another phone shows the number that applies to this one.
 * deviceInfo.productModel is the same string perf_capture.py writes from `param get const.product.model`
 * (HBN-AL80 here); an empty value just means bestFor falls back to the first sample.
 */
const DEVICE_MODEL: string = deviceInfo.productModel ?? '';

/**
 * The title IDs installed, with their names, WITHOUT walking any tree.
 *
 * For the callers that only need "which games are there and what are they called" — the settings page's save list is
 * the one that matters. listGames() is not usable there: on a cache miss it calls treeSize(), which walks every file
 * under a game (41k of them for a 14 GB pack) with no yield, so it blocks the UI thread and the page appeared to hang
 * (reported 2026-11-22). A name is two reads of nx2a-data.json; a size is the whole tree, and this does not need it.
 *
 * sizeBytes is -1: not measured, rather than 0, which would read as an empty game.
 */
export function listGameNames(filesDir: string): GameEntry[] {
  const root: string = gamesDir(filesDir);
  const out: GameEntry[] = [];
  let names: string[] = [];
  try {
    names = fs.listFileSync(root);
  } catch (e) {
    return out;
  }
  for (const titleId of names) {
    if (!/^[0-9A-F]{16}$/.test(titleId)) continue;
    const game: string = root + '/' + titleId;
    const name: string = readPackName(game);
    out.push({
      titleId: titleId,
      name: name.length > 0 ? name : titleId,
      nameZh: readPackNameZh(game),
      root: game,
      stamp: '',
      sizeBytes: -1,        // not measured here: see the comment above
      hasData: isStartable(game),
      iconPath: '',
      kept: false,
      stale: false,
      perf: null,
      lastLaunch: readLastLaunch(game)
    });
  }
  return out;
}


export interface GameEntry {
  titleId: string;      // the directory name, e.g. 01007EF00011E000
  name: string;         // a display name, from nx2a-data.json when it names one
  /**
   * The game's own Chinese title, from nx2a-data.json's `name_zh` (which the porter takes from the game's NACP).
   * '' when the pack carries none: an older pack has no such key, and a game with no Chinese entry in its control
   * data has no Chinese name to show. Callers pick it with displayName() so a missing one never blanks the card.
   */
  nameZh: string;
  root: string;         // the directory handed to startGame
  stamp: string;        // the pack stamp this data came from
  sizeBytes: number;    // bytes on disk (du-style sum of the tree)
  hasData: boolean;     // RomFS/ and mods/main.patched.bin both present
  iconPath: string;     // <root>/icon.jpg when the pack carries one, else ''
  /** The player locked this build: a host update does not rebuild it (NX Play's "Kept"). */
  kept: boolean;
  /**
   * The build predates the host code it was made from, so it may lack fixes the host now has.
   */
  stale: boolean;
  /**
   * The measurement to show for this device, or null when the game was never measured. Read from <root>/perf.json,
   * which survives a re-import because PackImport only clears mods/, RomFS/ and aoc/.
   */
  perf: PerfRecord | null;
  /**
   * When the player last started this game (epoch ms, from <root>/.last-launch); 0 = never launched.
   * listGames() sorts on it first, so the most recently launched game is the leftmost card in the library.
   */
  lastLaunch: number;
}

/** Marker file beside the game's data: epoch ms written by markGameLaunched() when the game is started. */
const LAST_LAUNCH_FILE: string = '/.last-launch';

/**
 * Record that the game was just started (epoch ms in <root>/.last-launch). listGames() reads it back and puts the
 * most recently launched game leftmost; the library page then opens focused on that card.
 */
export function markGameLaunched(root: string, when: number = Date.now()): void {
  try {
    const f = fs.openSync(root + LAST_LAUNCH_FILE, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
    try {
      fs.writeSync(f.fd, `${when}`);
    } finally {
      fs.closeSync(f);
    }
  } catch (e) {
    // a launch that cannot be recorded still plays: the card just stays where it was in the list
    dmhost.log(`library: could not record the launch of ${root}: ${e}`);
  }
}

/** Epoch ms of the last recorded launch (see markGameLaunched), or 0 when the game was never launched. */
export function readLastLaunch(root: string): number {
  try {
    const n: number = parseFloat(fs.readTextSync(root + LAST_LAUNCH_FILE).trim());
    return isNaN(n) || n < 0 ? 0 : n;
  } catch (e) {
    // no file: never launched through the library
    return 0;
  }
}

/**
 * The name a card shows: the Chinese title when the pack carries one, the pack's own name next, and the title ID as
 * the last resort. One place decides it, so every surface (grid, detail sheet, import banner) agrees.
 */
export function displayName(g: GameEntry): string {
  if (g.nameZh.length > 0) return g.nameZh;
  if (g.name.length > 0) return g.name;
  return g.titleId;
}

/** True for Switch 2 (Ounce) titles (0400..., matching dm/host/dm.h & nxguards.py). */
export function isSwitch2(titleId: string): boolean {
  return titleId.toUpperCase().startsWith('0400');
}

/**
 * Convert a sandbox file path into a URI ArkUI Image() can render reliably on HarmonyOS API 12-20.
 * Returns '' if the path is empty or unreadable.
 */
export function imageUriFor(path: string): string {
  if (!path || path.length === 0) return '';
  if (path.startsWith('file://')) return path;
  try {
    return fileUri.getUriFromPath(path);
  } catch (e) {
    return 'file://' + path;
  }
}

/**
 * How far along a game is, as NX Play's Game.State says it: the packages alone, extracted without the rewritten
 * modules, or ready to start.
 *
 * The three cases are not a single "hasData" boolean because the two failures need different answers: an
 * unextracted folder wants an import, an extracted one wants the pack's modules. A caller that only asks "can it
 * play" wants isComplete().
 */
export enum GameState {
  /** Only the packages: nothing extracted yet. */
  NotExtracted,
  /** RomFS is there but mods/main.patched.bin is not: the rewriter's output never arrived. */
  Extracted,
  /** Both are there: startGame can run it. */
  Ready
}

/**
 * Path to the main rewritten/translated code module on disk: AArch64 games ship `mods/main.patched.bin`,
 * while 32-bit ARM games (translated by arm32_xlate) ship `mods/main.tr.bin`. Returns '' when absent.
 */
export function mainModulePath(root: string): string {
  const arm64: string = root + '/mods/main.patched.bin';
  if (hasFile(arm64)) return arm64;
  const arm32: string = root + '/mods/main.tr.bin';
  if (hasFile(arm32)) return arm32;
  return '';
}

/**
 * Whether startGame can run this folder right now: exactly the two paths the loader opens, checked on disk.
 *
 * statSync (hasFile), not the cached hasData: a folder whose files were removed after the import kept its
 * .meta.json saying hasData true, so the card looked playable while Index found no game and fell back to the
 * self-test scene (Celeste's folder has RomFS/ but no mods/, measured 2026-11-21). The check is two stats.
 */
export function isStartable(root: string): boolean {
  return hasFile(root + '/RomFS') && mainModulePath(root).length > 0;
}

/** Which of the three a game is in, from what is on disk. */
export function gameState(g: GameEntry): GameState {
  if (isStartable(g.root)) return GameState.Ready;
  // the RomFS alone tells the two failures apart
  return hasFile(g.root + '/RomFS') ? GameState.Extracted : GameState.NotExtracted;
}

/** Whether the game can start: the one question most callers have. */
export function isComplete(g: GameEntry): boolean {
  return gameState(g) === GameState.Ready;
}

/** Whether the device holds a save for this game (a directory with something in it). */
export function hasSaveData(g: GameEntry): boolean {
  try {
    // the save folder is per title, beside the games; the caller's own path is the app's save root
    const dir: string = g.root.substring(0, g.root.lastIndexOf('/')) + '/../save/' + g.titleId;
    const names: string[] = fs.listFileSync(dir);
    return names.length > 0;
  } catch (e) {
    return false;
  }
}

/**
 * Lock or unlock a build (S5, NX Play's "Keep This Build").
 *
 * The marker is a file, not a preference: it travels with the game's folder, survives a reinstall of the app, and
 * a rebuild in another tool can see it. `keep` beside `mods/` is the whole protocol.
 */
export function setKept(root: string, kept: boolean): boolean {
  const path: string = root + '/keep';
  try {
    if (kept) {
      const f = fs.openSync(path, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE);
      fs.closeSync(f);
    } else {
      fs.unlinkSync(path);
    }
    return true;
  } catch (e) {
    return false;
  }
}

/**
 * Whether a path exists, without caring why it might not.
 *
 * statSync, not accessSync: on this platform accessSync does not throw for a path that is not there, so every game
 * came back as kept - both cards showed 已锁定 with no keep file on disk (measured 2026-11-16). statSync throws
 * ENOENT as it should, and the rest of this file already relies on that.
 */
function hasFile(path: string): boolean {
  try {
    fs.statSync(path);
    return true;
  } catch (e) {
    return false;
  }
}

/**
 * Whether a game's build predates the host code that made it.
 *
 * The comparison is by modification time, which is all the sandbox records: `mods/main.patched.bin` is written when
 * the game was built, and the host library is written when the host was. A build older than the library may be
 * missing fixes the library now has - NX Play calls the same thing "App out of date" and offers a rebuild.
 *
 * Both files must be there for the answer to mean anything: a game with no build yet is not stale, it is unbuilt,
 * and saying so is the state badge's job.
 */
function isStaleBuild(root: string): boolean {
  try {
    // The build's date is the rewritten module's. The host's date is NOT on the filesystem the app can read: the
    // library lives inside the HAP, not in the sandbox (measured 2026-11-16: nothing named libdmhost.so is under
    // the app's data folder). So the comparison is against the pack's own manifest, which the import writes when
    // it stages the data: a module older than the data that was staged with it means the module is from an
    // earlier round.
    const modPath: string = mainModulePath(root);
    if (!modPath.length) return false;
    const built: number = fs.statSync(modPath).mtime * 1000;
    const staged: number = fs.statSync(root + '/nx2a-data.json').mtime * 1000;
    // a minute of slack: both are written seconds apart in the same round
    return built + 60000 < staged;
  } catch (e) {
    return false;
  }
}

/**
 * The cached metadata a game's directory keeps, so listing does not walk 41k files.
 *
 * Written once after an import (the import already knows the size and stamp), read on every library load. A
 * missing or stale cache falls back to a real walk, and the walk's answer is written back.
 */
interface GameMeta {
  stamp: string;
  name: string;
  /** The pack's Chinese title; absent in a cache written before this field existed, which reads as no Chinese name. */
  nameZh?: string;
  sizeBytes: number;
  hasData: boolean;
  icon: string;
}

const META_FILE: string = '/.meta.json';

// ---- S3: the shared import state, so the picker path and the loopback (debug) path feed one progress UI ----

/** What one import is doing, for the banner and the panel. */
export class ImportStatus {
  /** The game's display name. */
  static gameName: string = '';
  /** The title ID being imported. */
  static titleId: string = '';
  /** Bytes of work done: the download's bytes plus the unpack's bytes, over the same total. */
  static doneBytes: number = 0;
  /** The total the work is measured against: 80 + tarSize of the container. */
  static totalBytes: number = 0;
  /** Which phase the import is in, for the caption. */
  static phase: string = '';   // '' = idle, 'download' | 'unpack'
  /** The file being written, single line, for the panel. */
  static currentFile: string = '';
  /** An error message, set when the import failed; the banner clears on read. */
  static error: string = '';
  /** Whether an import is running at all. */
  static active: boolean = false;
  /** Sliding samples for the rate estimate: {t: ms since start, bytes: done}. */
  private static samples: ImportSample[] = [];
  private static startedAt: number = 0;

  static begin(gameName: string, titleId: string, totalBytes: number): void {
    ImportStatus.gameName = gameName;
    ImportStatus.titleId = titleId;
    ImportStatus.totalBytes = totalBytes > 0 ? totalBytes : 1;
    ImportStatus.doneBytes = 0;
    ImportStatus.phase = 'download';
    ImportStatus.currentFile = '';
    ImportStatus.error = '';
    ImportStatus.active = true;
    ImportStatus.samples = [];
    ImportStatus.startedAt = Date.now();
  }

  /** Record progress. Call at most every 2 s (a sample denser than that only jitters the estimate). */
  static tick(doneBytes: number, phase: string, currentFile: string): void {
    ImportStatus.doneBytes = doneBytes;
    ImportStatus.phase = phase;
    ImportStatus.currentFile = currentFile;
    if (ImportStatus.samples.length === 0 ||
      Date.now() - ImportStatus.startedAt - ImportStatus.samples[ImportStatus.samples.length - 1].t >= 2000) {
      ImportStatus.samples.push({ t: Date.now() - ImportStatus.startedAt, bytes: doneBytes });
      if (ImportStatus.samples.length > 6) ImportStatus.shift();
    }
  }

  private static shift(): void {
    ImportStatus.samples.splice(0, ImportStatus.samples.length - 6);
  }

  /** 0..100, floor. */
  static percent(): number {
    if (ImportStatus.totalBytes <= 0) return 0;
    return Math.min(100, Math.floor(ImportStatus.doneBytes * 100 / ImportStatus.totalBytes));
  }

  /**
   * The remaining-time estimate from the last ~10 s of samples.
   *
   * Returns '' for the first 15 s (the number jumps before the window fills) and after a stall (the estimate
   * climbs to minutes when the rate falls to zero, which is worse than no number).
   */
  static remaining(): string {
    if (ImportStatus.samples.length < 3) return '';
    const first: ImportSample = ImportStatus.samples[0];
    const last: ImportSample = ImportStatus.samples[ImportStatus.samples.length - 1];
    const dt: number = last.t - first.t;
    if (dt < 5000) return '';
    const db: number = last.bytes - first.bytes;
    if (db <= 0) return '';   // stalled: no estimate is better than a climbing one
    const rate: number = db / dt;   // bytes per ms
    const seconds: number = Math.round((ImportStatus.totalBytes - ImportStatus.doneBytes) / rate / 1000);
    if (seconds < 60) return `约 ${seconds} 秒`;
    if (seconds < 3600) return `约 ${Math.round(seconds / 60)} 分钟`;
    return `约 ${(seconds / 3600).toFixed(1)} 小时`;
  }

  static fail(message: string): void {
    ImportStatus.error = message;
    ImportStatus.active = false;
  }

  static finish(): void {
    ImportStatus.active = false;
    ImportStatus.phase = '';
  }
}

interface ImportSample {
  t: number;
  bytes: number;
}

/** Read the cached metadata, or null when it is absent or unreadable. */
function readMeta(root: string): GameMeta | null {
  try {
    const text: string = fs.readTextSync(root + META_FILE);
    const j = JSON.parse(text) as Record<string, Object>;
    const stamp = j['stamp'];
    const name = j['name'];
    const nameZh = j['nameZh'];
    const size = j['sizeBytes'];
    const has = j['hasData'];
    const icon = j['icon'];
    return {
      stamp: typeof stamp === 'string' ? stamp : '',
      name: typeof name === 'string' ? name : '',
      // a cache written before this field existed has no key: '' reads as "no Chinese name", never as a stale one
      nameZh: typeof nameZh === 'string' ? nameZh : '',
      sizeBytes: typeof size === 'number' ? size : 0,
      hasData: has === true,
      icon: typeof icon === 'string' ? icon : ''
    };
  } catch (e) {
    return null;
  }
}

/**
 * Write the cache for a game. Called after an import, when the size and stamp are already known, and by the
 * library after a real walk that found no cache.
 */
export function writeMeta(root: string, stamp: string, name: string, sizeBytes: number,
                          hasData: boolean, icon: string, nameZh: string = ''): void {
  const meta: GameMeta = { stamp: stamp, name: name, nameZh: nameZh, sizeBytes: sizeBytes, hasData: hasData, icon: icon };
  try {
    const f = fs.openSync(root + META_FILE, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
    try {
      fs.writeSync(f.fd, JSON.stringify(meta));
    } finally {
      fs.closeSync(f);
    }
  } catch (e) {
    // a cache that cannot be written only costs a walk next time
  }
}

/** The games directory, beside the per-game folders. */
export function gamesDir(filesDir: string): string {
  return filesDir + '/games';
}

/**
 * Measure one directory tree asynchronously via the native POSIX worker thread (no UI blocking, no truncation,
 * raw byte filenames, O_NOFOLLOW). Returns -1 on error.
 */
export async function measureGameSizeAsync(root: string): Promise<number> {
  try {
    const n: number = await dmhost.treeSize(root);
    return typeof n === 'number' && !isNaN(n) ? n : -1;
  } catch (e) {
    dmhost.log(`library: treeSize failed for ${root}: ${e}`);
    return -1;
  }
}

/**
 * Fill in .meta.json sizes for games currently marked -1 (cache miss or fresh import) off the UI thread.
 * Returns true when at least one game's cached size was updated.
 */
export async function refreshMissingSizesAsync(entries: GameEntry[], attempted: Set<string>, skipTitle: string): Promise<boolean> {
  let updated: boolean = false;
  for (const g of entries) {
    if (g.sizeBytes >= 0) continue;
    if (skipTitle.length > 0 && g.titleId === skipTitle) continue;
    const key: string = `${g.titleId}:${g.stamp}`;
    if (attempted.has(key)) continue;
    attempted.add(key);
    const bytes: number = await measureGameSizeAsync(g.root);
    if (bytes < 0) continue;
    // Skip writeback if the game was deleted or replaced while the worker walked it.
    let curStamp: string = '';
    let stillDir: boolean = false;
    try {
      stillDir = fs.lstatSync(g.root).isDirectory();
      if (stillDir) curStamp = fs.readTextSync(g.root + '/.stamp').trim();
    } catch (e) {
      if (!stillDir) continue;
      curStamp = '';
    }
    if (!stillDir || curStamp !== g.stamp) continue;
    const iconRel: string = g.iconPath.length > 0 ? 'icon.jpg' : '';
    writeMeta(g.root, g.stamp, g.name, bytes, isStartable(g.root), iconRel, g.nameZh);
    updated = true;
  }
  return updated;
}

/** Read the pack's own metadata file when it names a display name. */
export function readPackName(root: string): string {
  try {
    const text: string = fs.readTextSync(root + '/nx2a-data.json');
    const j: object = JSON.parse(text) as object;
    const rec = j as Record<string, Object>;
    const n = rec['name'];
    if (typeof n === 'string' && n.length > 0) return n;
    const t = rec['title'];
    if (typeof t === 'string' && t.length > 0) return t;
  } catch (e) {
    // no metadata, or it has no name: the title ID stands in
  }
  return '';
}

/**
 * The pack's Chinese title, from nx2a-data.json's `name_zh`.
 *
 * The porter writes that key from the game's own control data (nacp.name_zh), so it is the publisher's title, not a
 * translation this app made up. '' when the key is absent: a pack built before the key existed, or a game whose NACP
 * has no Chinese entry. Both cases must stay silent rather than fall back to a guess.
 */
export function readPackNameZh(root: string): string {
  try {
    const text: string = fs.readTextSync(root + '/nx2a-data.json');
    const j: object = JSON.parse(text) as object;
    const rec = j as Record<string, Object>;
    const n = rec['name_zh'];
    if (typeof n === 'string' && n.length > 0) return n;
  } catch (e) {
    // no metadata, or an older pack without the key: no Chinese name, which displayName() handles
  }
  return '';
}

/**
 * List the installed games: most recently launched first (the library's leftmost card is the game the player
 * started last), then the games never launched in the old order, newest stamp first.
 *
 * Each game's directory carries a .meta.json written at import time, so a load costs one read per game instead of
 * a walk over 41k files (measured: 500 ms for five games without the cache). A game whose cache is missing or
 * whose stamp no longer matches its .stamp gets a real walk, and the result is cached for next time.
 */
export function listGames(filesDir: string): GameEntry[] {
  const base: string = gamesDir(filesDir);
  let names: string[] = [];
  try {
    names = fs.listFileSync(base);
  } catch (e) {
    return [];
  }
  const out: GameEntry[] = [];
  for (const titleId of names) {
    if (!/^[0-9A-Fa-f]{16}$/.test(titleId)) continue;
    const root: string = base + '/' + titleId;
    let isDir: boolean = false;
    try {
      isDir = fs.statSync(root).isDirectory();
    } catch (e) {
      isDir = false;
    }
    if (!isDir) continue;

    let stamp: string = '';
    try {
      stamp = fs.readTextSync(root + '/.stamp').trim();
    } catch (e) {
      stamp = '';
    }

    const cached: GameMeta | null = readMeta(root);
    let name: string = '';
    let nameZh: string = '';
    let size: number = 0;
    let hasData: boolean = false;
    let icon: string = '';

    if (cached !== null && cached.stamp === stamp) {
      name = cached.name;
      nameZh = cached.nameZh !== undefined ? cached.nameZh : '';
      size = cached.sizeBytes;
      hasData = cached.hasData;
      icon = cached.icon;
      // The cache is only trusted for the expensive fields (name, size, icon). Whether the game can start is two
      // stats, and it is the field the launch decision depends on: a folder edited after the import must not keep
      // reading "ready" here (and then fail in Index).
      const nowStartable: boolean = isStartable(root);
      if (nowStartable !== hasData) {
        hasData = nowStartable;
        writeMeta(root, stamp, name, size, hasData, icon, nameZh);
      }
    } else {
      // no cache, or it describes a different pack: walk once and remember the answer
      hasData = isStartable(root);
      name = readPackName(root);
      nameZh = readPackNameZh(root);
      // Defer the full tree walk off the UI thread (LibraryPage fills it in via measureGameSizeAsync / dmhost.treeSize)
      // so a 300k-entry pack (e.g. TOTK) never trips THREAD_BLOCK_3S/6S on a cold cache miss.
      size = -1;
      icon = '';
      try {
        if (fs.accessSync(root + '/icon.jpg')) icon = 'icon.jpg';
      } catch (e) {
        icon = '';
      }
      writeMeta(root, stamp, name, size, hasData, icon, nameZh);
    }

    out.push({
      titleId: titleId,
      name: name.length > 0 ? name : titleId,
      nameZh: nameZh,
      root: root,
      stamp: stamp,
      sizeBytes: size,
      hasData: hasData,
      iconPath: icon.length > 0 ? root + '/' + icon : '',
      // A `keep` file in the game folder is the player's promise: this build stays as it is, whatever the host
      // becomes. NX Play writes the same marker in a build folder (Library+GameSettings.swift).
      kept: hasFile(root + '/keep'),
      // The build is older than the host code it was made from. The mods' own stamp is the build's date; the host
      // library's mtime is the code's. A missing pair says nothing, so it is not stale.
      stale: isStaleBuild(root),
      // Read on every scan rather than cached: perf.json is small, it changes without the pack's stamp changing (a
      // fresh measurement never touches the data), and a cached copy would show a stale number after a re-measure.
      perf: bestFor(readPerf(root), DEVICE_MODEL),
      lastLaunch: readLastLaunch(root)
    });
  }
  // Most recently launched first: the leftmost card is the game the player started last, then the ones before it
  // in recency order. Games never launched (lastLaunch 0) follow in the old order, newest stamp first.
  out.sort((a: GameEntry, b: GameEntry): number => {
    if (a.lastLaunch !== b.lastLaunch) return b.lastLaunch - a.lastLaunch;
    return a.stamp < b.stamp ? 1 : (a.stamp > b.stamp ? -1 : 0);
  });
  dmhost.log(`library: listGames -> ${out.length} game(s): ${out.map((g: GameEntry): string => g.titleId + (g.perf !== null ? '(perf)' : '')).join(' ')}`);
  return out;
}

/**
 * Delete one game's data asynchronously on the native worker thread (raw POSIX byte names + O_NOFOLLOW).
 * Prevents UI THREAD_BLOCK_6S watchdogs on multi-GB packs and survives corrupted non-UTF-8 filenames.
 */
export async function deleteGameAsync(filesDir: string, titleId: string): Promise<boolean> {
  if (!/^[0-9A-Fa-f]{16}$/.test(titleId)) return false;
  const root: string = gamesDir(filesDir) + '/' + titleId;
  try {
    return await dmhost.removeTree(root);
  } catch (e) {
    dmhost.log(`library: deleteGameAsync failed for ${titleId}: ${e}`);
    return false;
  }
}

/** Delete one game's data. Returns false when the directory was not there. */
export function deleteGame(filesDir: string, titleId: string): boolean {
  if (!/^[0-9A-Fa-f]{16}$/.test(titleId)) return false;
  const root: string = gamesDir(filesDir) + '/' + titleId;
  let isDir: boolean = false;
  try {
    isDir = fs.lstatSync(root).isDirectory();
  } catch (e) {
    return false;
  }
  if (!isDir) return false;
  removeTree(root);
  try {
    return !fs.accessSync(root);
  } catch (e) {
    return true;
  }
}

/** Remove a directory tree bottom-up (rmdir is not recursive on this platform). */
export function removeTree(path: string): boolean {
  let isDir: boolean = false;
  try {
    isDir = fs.lstatSync(path).isDirectory();
  } catch (e) {
    return false;
  }
  if (!isDir) {
    try {
      fs.unlinkSync(path);
      return true;
    } catch (e) {
      return false;
    }
  }
  let names: string[] = [];
  try {
    names = fs.listFileSync(path);
  } catch (e) {
    names = [];
  }
  for (const name of names) {
    removeTree(path + '/' + name);
  }
  try {
    fs.rmdirSync(path);
    return true;
  } catch (e) {
    return false;
  }
}

/** A human size for the library row. */
export function humanSize(bytes: number): string {
  // -1 means "not measured" (treeSize ran out of budget), and must not print as "-1 B": that reads as a broken
  // value rather than an unknown one.
  if (bytes < 0) return '未测';
  if (bytes >= 1 << 30) return `${(bytes / (1 << 30)).toFixed(1)} GB`;
  if (bytes >= 1 << 20) return `${(bytes / (1 << 20)).toFixed(0)} MB`;
  if (bytes >= 1 << 10) return `${(bytes / (1 << 10)).toFixed(0)} KB`;
  return `${bytes} B`;
}

/** What a data check found. */
export interface VerifyResult {
  ok: boolean;
  /** A sentence for the user: what is there, or what is missing. */
  detail: string;
  /** The paths the check looked for, for the detail line. */
  checked: string[];
}

/**
 * Check one game's tree against what startGame needs.
 *
 * Not a hash of 14 GB - that would take minutes and answer a question nobody asked. It confirms the two things
 * the loader actually opens (RomFS/ and mods/main.patched.bin), the pack's own metadata, and that the stamp is
 * still the one the import wrote. A missing piece is named so the user knows what to re-import.
 */
export function verifyGame(root: string): VerifyResult {
  const checked: string[] = [];
  const missing: string[] = [];
  const need: string[] = ['RomFS', 'nx2a-data.json', '.stamp'];
  for (const rel of need) {
    checked.push(rel);
    let there: boolean = false;
    try {
      there = fs.accessSync(root + '/' + rel);
    } catch (e) {
      there = false;
    }
    if (!there) missing.push(rel);
  }
  checked.push('mods/main.patched.bin | mods/main.tr.bin');
  if (!mainModulePath(root).length) missing.push('mods/main.patched.bin');
  if (missing.length === 0) {
    return { ok: true, detail: '数据完整，可以运行', checked: checked };
  }
  return {
    ok: false,
    detail: `缺少 ${missing.join('、')}，请重新导入`,
    checked: checked
  };
}

/** The stamp a game's tree currently carries, for the detail sheet. */
export function gameStamp(root: string): string {
  try {
    return fs.readTextSync(root + '/.stamp').trim();
  } catch (e) {
    return '';
  }
}

/** The pack's own metadata, for the detail sheet's version line. */
export function gameVersion(root: string): string {
  try {
    const text: string = fs.readTextSync(root + '/nx2a-data.json');
    const j = JSON.parse(text) as Record<string, Object>;
    const d = j['display'];
    const v = j['version'];
    if (typeof d === 'string' && d.length > 0) return d;
    if (typeof v === 'string' && v.length > 0) return v;
  } catch (e) {
    // no metadata: the line stays empty
  }
  return '';
}

// ---- the settings page's data group: what the sandbox is using, and what can be thrown away ----

/** Exact bytes occupied by all game trees, walked asynchronously on the native POSIX worker thread. */
export async function gamesSize(filesDir: string): Promise<number> {
  return await measureGameSizeAsync(gamesDir(filesDir));
}

/**
 * Bytes of throwaway cache: a downloaded pack, its .part, and the temp dir.
 *
 * The unpacked game data is not cache - it is the install - so it is never counted here.
 */
export function cacheSize(filesDir: string, cacheDir: string): number {
  let total: number = 0;
  const names: string[] = ['/pack.nxpk', '/pack.nxpk.part'];
  for (const n of names) {
    try {
      const st = fs.statSync(cacheDir + n);
      if (st.isFile()) total += st.size;
    } catch (e) {
      // not there
    }
  }
  return total;
}

/**
 * Delete the throwaway cache and report the bytes freed.
 *
 * Only the two pack files: a .part is an unfinished import, so the confirm dialog says its progress is lost,
 * and nothing under files/ is touched.
 */
export function clearCache(cacheDir: string): number {
  const freed: number = cacheSize('', cacheDir);
  for (const n of ['/pack.nxpk', '/pack.nxpk.part']) {
    try {
      fs.unlinkSync(cacheDir + n);
    } catch (e) {
      // already gone, or not ours to remove
    }
  }
  return freed;
}
