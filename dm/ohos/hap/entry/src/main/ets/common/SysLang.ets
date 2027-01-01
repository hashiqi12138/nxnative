/*
 * SysLang.ets - the system language (设置 → 系统语言).
 *
 * The language a game speaks is the host's DM_LANG switch, which the native layer reads from the game's own
 * env.txt when it starts (front_ohos.c's env_file: KEY=VALUE per line, # comments). The setting therefore
 * belongs to the launcher, and its effect is a line-level edit of every installed game's env.txt: the
 * DM_LANG= line is rewritten in place, appended when absent, and the file is created (the standard three
 * lines) when a game has none yet. Every other line belongs to the porter - keep them and their order.
 *
 * The value is the Switch system-language spelling (zh-Hans, zh-Hant, ja, en-US, fr, de, it, es); a game
 * without text for that language falls back to English itself, so the settings page says so in small print.
 */

import { preferences } from '@kit.ArkData';
import { fileIo as fs } from '@kit.CoreFileKit';
import { common } from '@kit.AbilityKit';
import { gamesDir } from '../pages/GameLibrary';

/** The shared app-wide store the settings page already uses for audio / aspect / op-mode. */
export const SYS_LANG_STORE: string = 'library';
export const SYS_LANG_KEY: string = 'sys_lang';
/** Switch's system language names: zh-Hans is the default. */
export const SYS_LANG_DEFAULT: string = 'zh-Hans';

export interface SysLangOption {
  value: string;
  label: string;
}

/** The eight system languages a Switch offers, in the console's own order. */
export const SYS_LANG_OPTIONS: SysLangOption[] = [
  { value: 'zh-Hans', label: '简体中文' },
  { value: 'zh-Hant', label: '繁體中文' },
  { value: 'ja', label: '日本語' },
  { value: 'en-US', label: 'English' },
  { value: 'fr', label: 'Français' },
  { value: 'de', label: 'Deutsch' },
  { value: 'it', label: 'Italiano' },
  { value: 'es', label: 'Español' }
];

export function isSysLang(value: string): boolean {
  for (let i = 0; i < SYS_LANG_OPTIONS.length; i++) {
    if (SYS_LANG_OPTIONS[i].value === value) return true;
  }
  return false;
}

export function sysLangLabel(value: string): string {
  for (let i = 0; i < SYS_LANG_OPTIONS.length; i++) {
    if (SYS_LANG_OPTIONS[i].value === value) return SYS_LANG_OPTIONS[i].label;
  }
  return value;
}

/** The stored system language, read synchronously (used on the launch path); default zh-Hans. */
export function readSysLangSync(ctx: common.Context): string {
  try {
    const lib: preferences.Preferences = preferences.getPreferencesSync(ctx, { name: SYS_LANG_STORE });
    const v: string = lib.getSync(SYS_LANG_KEY, SYS_LANG_DEFAULT) as string;
    if (typeof v === 'string' && isSysLang(v)) return v;
  } catch (e) {
    // an unreadable store behaves like the default
  }
  return SYS_LANG_DEFAULT;
}

function writeTextFile(path: string, content: string): boolean {
  try {
    const f = fs.openSync(path, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
    try {
      fs.writeSync(f.fd, content);
    } finally {
      fs.closeSync(f);
    }
    return true;
  } catch (e) {
    return false;
  }
}

/** The three lines a fresh env.txt gets: the language plus the standard frame target and shared font. */
function freshEnv(lang: string): string {
  return `DM_LANG=${lang}\nDM_FPS_TARGET=60\nDM_SHARED_FONT_EXT=nintendo_ext.ttf\n`;
}

/**
 * Write the language into one game's env.txt.
 *
 * Line-level: an existing DM_LANG= line is replaced in place (its line ending kept), a missing one is appended
 * on its own line, and a missing file is created with the standard three lines. Other lines - the porter's
 * switches and comments - are left exactly as they were, in order. Returns true when env.txt now carries the
 * value.
 */
export function applySysLangToGame(root: string, lang: string): boolean {
  const value: string = isSysLang(lang) ? lang : SYS_LANG_DEFAULT;
  try {
    if (!fs.accessSync(root)) return false;   // not an installed game (any more)
  } catch (e) {
    return false;
  }
  const path: string = root + '/env.txt';
  let text: string = '';
  let exists: boolean = false;
  try {
    text = fs.readTextSync(path);
    exists = true;
  } catch (e) {
    exists = false;
  }
  if (!exists) {
    return writeTextFile(path, freshEnv(value));
  }
  const lines: string[] = text.split('\n');
  let replaced: boolean = false;
  for (let i = 0; i < lines.length; i++) {
    let body: string = lines[i];
    let tail: string = '';
    if (body.endsWith('\r')) {
      body = body.substring(0, body.length - 1);
      tail = '\r';
    }
    if (body.startsWith('DM_LANG=')) {
      lines[i] = `DM_LANG=${value}` + tail;
      replaced = true;
      break;
    }
  }
  if (replaced) {
    const next: string = lines.join('\n');
    if (next === text) return true;   // already up to date: do not rewrite the file
    return writeTextFile(path, next);
  }
  // No DM_LANG= line (an older pack): append one, keeping the file's own ending style.
  let out: string = text;
  if (out.length > 0 && !out.endsWith('\n')) out += '\n';
  out += `DM_LANG=${value}`;
  if (text.endsWith('\n')) out += '\n';
  return writeTextFile(path, out);
}

/** Every installed game directory under <filesDir>/games (title-id named folders only). */
export function installedGameRoots(filesDir: string): string[] {
  const out: string[] = [];
  const base: string = gamesDir(filesDir);
  try {
    const names: string[] = fs.listFileSync(base);
    for (let i = 0; i < names.length; i++) {
      if (/^[0-9A-Fa-f]{16}$/.test(names[i])) out.push(base + '/' + names[i]);
    }
  } catch (e) {
    // no games directory yet: nothing to update
  }
  return out;
}

/** Apply the language to every installed game; returns how many games' env.txt were written. */
export function applySysLangToAllGames(filesDir: string, lang: string): number {
  const roots: string[] = installedGameRoots(filesDir);
  let n: number = 0;
  for (let i = 0; i < roots.length; i++) {
    if (applySysLangToGame(roots[i], lang)) n++;
  }
  return n;
}