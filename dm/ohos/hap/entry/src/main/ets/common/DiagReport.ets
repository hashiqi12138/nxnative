/*
 * DiagReport.ets — on-device diagnostic packager, post-crash detector, exporter & uploader (P0/P1/P2).
 *
 * Packages a self-contained .nxreport.zip (using @kit.BasicServicesKit zlib.compressFile) with:
 *   manifest.json, state.json, host.log (+ host_prev.log), crash.txt (+ crash_last.txt),
 *   session_events.ndjson, env.txt, profile.tsv, nx2a-data.json, input.keys,
 *   optional save.nxsave, optional captured_shaders/*.bin (capped at 50 files / 8 MB),
 *   and optional frame-history trigger (dmhost.dumpFrames).
 *
 * Zero-PC delivery:
 *   - Save to user storage via picker.DocumentViewPicker.save()
 *   - Upload to LAN pack_server (POST /report) or opt-in cloud relay -> short diagnostic code (D-XXXX)
 *   - Copy diagnostic summary / GitHub Issue template to system pasteboard
 */

import dmhost from 'libdmhost.so';
import { fileIo as fs, picker } from '@kit.CoreFileKit';
import { deviceInfo, pasteboard, zlib } from '@kit.BasicServicesKit';
import { bundleManager, common } from '@kit.AbilityKit';
import { http } from '@kit.NetworkKit';
import { preferences } from '@kit.ArkData';
import { packSave, saveDir, SaveProgress } from '../pages/SaveData';
import { PREF_SOURCE, normalizeSource } from '../pages/RemoteLibrary';

export const PREF_DIAG_RELAY: string = 'diag_relay_url';
export const DEFAULT_DIAG_RELAY: string = 'https://diag.hashiqi12138.ccwu.cc';
const PREF_CRASH_ACK: string = 'crash_ack_map';

export interface BuildInfo {
  gitSha: string;
  buildDate: string;
  arch: string;
  versionName: string;
  versionCode: number;
  deviceModel: string;
  osFullName: string;
}

export interface DiagStats {
  fpsNow: number;
  fpsAvgMs: number;
  fpsAvg10: number;
  frame: number;
  shaderHit: number;
  shaderMiss: number;
  draws: number;
  skipProg: number;
  skipRt: number;
  skipPipe: number;
  passes: number;
  pipesBuilt: number;
  rssMb: number;
  vszMb: number;
  redCount: number;
  logCount: number;
}

export interface CrashInfo {
  titleId: string;
  gameName: string;
  filePath: string;
  mtimeMs: number;
  signal: string;
  pc: string;
  summary: string;
}

export interface ReportOptions {
  titleId: string;
  gameName: string;
  category: string;
  note: string;
  inGame: boolean;
  includeSave: boolean;
  includeShaders: boolean;
  includeFrames: boolean;
}

export interface ReportResult {
  ok: boolean;
  folderPath: string;
  zipPath: string;
  zipBytes: number;
  saveFiles: number;
  shaderFiles: number;
  error: string;
}

export interface UploadResult {
  ok: boolean;
  code: string;
  endpoint: string;
  error: string;
}

export interface LocalReportEntry {
  titleId: string;
  gameName: string;
  id: string;
  folderPath: string;
  zipPath: string;
  bytes: number;
  whenMs: number;
  category: string;
  note: string;
}

interface StateJson {
  title: string;
  name: string;
  when: number;
  saveFiles: number;
  shaderFiles: number;
  fps: string;
  frame: number;
  category: string;
  note: string;
  inGame: boolean;
  deviceModel: string;
  osFullName: string;
  versionName: string;
  versionCode: number;
  gitSha: string;
}

interface ManifestFileMeta {
  bytes: number;
}

interface OnDeviceManifest {
  format: string;
  created: string;
  trigger: string;
  title: string;
  name: string;
  category: string;
  note: string;
  deviceModel: string;
  osFullName: string;
  versionName: string;
  versionCode: number;
  gitSha: string;
  save: string;
  files: Record<string, ManifestFileMeta>;
}

/** Query real bundle version, device info, and native gitSha. */
export function getBuildInfo(): BuildInfo {
  let versionName: string = '1.0.0';
  let versionCode: number = 0;
  try {
    const bi = bundleManager.getBundleInfoForSelfSync(bundleManager.BundleFlag.GET_BUNDLE_INFO_DEFAULT);
    if (bi.versionName && bi.versionName.length > 0) versionName = bi.versionName;
    if (typeof bi.versionCode === 'number') versionCode = bi.versionCode;
  } catch (_e) {
    // fallback defaults
  }
  let gitSha: string = 'dev';
  let buildDate: string = '';
  let arch: string = 'aarch64-linux-ohos';
  try {
    const nb = dmhost.getBuildInfo() as Record<string, string>;
    if (nb && typeof nb['gitSha'] === 'string' && nb['gitSha'].length > 0) gitSha = nb['gitSha'];
    if (nb && typeof nb['buildDate'] === 'string') buildDate = nb['buildDate'];
    if (nb && typeof nb['arch'] === 'string') arch = nb['arch'];
  } catch (_e) {
    // older native lib
  }
  return {
    gitSha: gitSha,
    buildDate: buildDate,
    arch: arch,
    versionName: versionName,
    versionCode: versionCode,
    deviceModel: deviceInfo.productModel ?? 'unknown',
    osFullName: deviceInfo.osFullName ?? ''
  };
}

/** Read live telemetry stats from libdmhost.so (lock-free/lightweight). */
export function readDiagStats(): DiagStats {
  const zero: DiagStats = {
    fpsNow: 0, fpsAvgMs: 0, fpsAvg10: 0, frame: 0,
    shaderHit: 0, shaderMiss: 0, draws: 0, skipProg: 0, skipRt: 0, skipPipe: 0,
    passes: 0, pipesBuilt: 0, rssMb: 0, vszMb: 0, redCount: 0, logCount: 0
  };
  try {
    const r = dmhost.getDiagStats() as Record<string, number>;
    if (!r) return zero;
    return {
      fpsNow: Math.round(r['fpsNow'] ?? 0),
      fpsAvgMs: Math.round((r['fpsAvgMs'] ?? 0) * 10) / 10,
      fpsAvg10: Math.round(r['fpsAvg10'] ?? 0),
      frame: Math.round(r['frame'] ?? 0),
      shaderHit: Math.round(r['shaderHit'] ?? 0),
      shaderMiss: Math.round(r['shaderMiss'] ?? 0),
      draws: Math.round(r['draws'] ?? 0),
      skipProg: Math.round(r['skipProg'] ?? 0),
      skipRt: Math.round(r['skipRt'] ?? 0),
      skipPipe: Math.round(r['skipPipe'] ?? 0),
      passes: Math.round(r['passes'] ?? 0),
      pipesBuilt: Math.round(r['pipesBuilt'] ?? 0),
      rssMb: Math.round((r['rssMb'] ?? 0) * 10) / 10,
      vszMb: Math.round((r['vszMb'] ?? 0) * 10) / 10,
      redCount: Math.round(r['redCount'] ?? 0),
      logCount: Math.round(r['logCount'] ?? 0)
    };
  } catch (_e) {
    return zero;
  }
}

/** Read recent log lines from ohos_log.c ring buffer. */
export function readRecentLogs(onlyRed: boolean, maxLines: number): string[] {
  try {
    const lines = dmhost.getRecentLogs(onlyRed, maxLines) as string[];
    return Array.isArray(lines) ? lines : [];
  } catch (_e) {
    return [];
  }
}

/** Copy plain text to HarmonyOS system pasteboard. */
export async function copyToClipboard(text: string): Promise<boolean> {
  try {
    const data = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, text);
    const pb = pasteboard.getSystemPasteboard();
    await pb.setData(data);
    return true;
  } catch (_e) {
    return false;
  }
}

function readGameDisplayName(gameDir: string, titleId: string): string {
  try {
    const raw = fs.readTextSync(`${gameDir}/nx2a-data.json`);
    const obj = JSON.parse(raw) as Record<string, Object>;
    const zh = obj['name_zh'];
    if (typeof zh === 'string' && zh.length > 0) return zh;
    const en = obj['name'];
    if (typeof en === 'string' && en.length > 0) return en;
  } catch (_e) {
    // fallback to titleId
  }
  return titleId;
}

function parseCrashSnippet(raw: string): string[] {
  let sig: string = 'UNKNOWN';
  let pc: string = '';
  const lines = raw.split('\n');
  for (const ln of lines) {
    if (ln.indexOf('[dm] CRASH') >= 0) {
      const idx = ln.indexOf('sig=');
      if (idx >= 0) sig = 'sig=' + ln.substring(idx + 4).trim().split(' ')[0];
    }
    const pcIdx = ln.indexOf('pc=');
    if (pcIdx >= 0 && pc.length === 0) {
      pc = ln.substring(pcIdx + 3).trim().split(' ')[0];
    }
  }
  return [sig, pc];
}

function hasRealCrash(raw: string): boolean {
  return raw.indexOf('[gate]') >= 0 || raw.indexOf('[dirty]') >= 0 || raw.indexOf('[dm] CRASH') >= 0;
}

/**
 * Scan installed games for the newest unacknowledged crash report (crash.txt or crash_last.txt).
 * Fast: only stats/reads tiny crash files, never walks RomFS.
 */
export async function detectUnackedCrash(ctx: common.Context | undefined): Promise<CrashInfo | null> {
  if (!ctx) return null;
  const filesDir: string = ctx.filesDir;
  const gamesRoot: string = `${filesDir}/games`;
  let ackMap: Record<string, number> = {};
  try {
    const p = await preferences.getPreferences(ctx, 'library');
    const rawAck = p.getSync(PREF_CRASH_ACK, '{}') as string;
    ackMap = JSON.parse(rawAck) as Record<string, number>;
  } catch (_e) {
    ackMap = {};
  }

  let names: string[] = [];
  try {
    names = fs.listFileSync(gamesRoot);
  } catch (_e) {
    return null;
  }

  let newest: CrashInfo | null = null;
  for (const tid of names) {
    if (!/^[0-9A-Fa-f]{16}$/.test(tid)) continue;
    const gdir: string = `${gamesRoot}/${tid}`;
    const cands: string[] = [`${gdir}/crash.txt`, `${gdir}/crash_last.txt`];
    for (const cpath of cands) {
      try {
        const st = fs.statSync(cpath);
        if (st.size <= 0) continue;
        const mtimeMs: number = st.mtime * 1000;
        const acked: number = ackMap[tid] ?? 0;
        if (mtimeMs <= acked) continue;
        const raw: string = fs.readTextSync(cpath);
        if (!hasRealCrash(raw)) continue;
        const parsed = parseCrashSnippet(raw);
        if (newest === null || mtimeMs > newest.mtimeMs) {
          const gname: string = readGameDisplayName(gdir, tid);
          newest = {
            titleId: tid,
            gameName: gname,
            filePath: cpath,
            mtimeMs: mtimeMs,
            signal: parsed[0],
            pc: parsed[1],
            summary: `${gname} 上次运行异常退出（${parsed[0]}${parsed[1].length > 0 ? ', ' + parsed[1] : ''}）`
          };
        }
      } catch (_e) {
        // file absent
      }
    }
  }
  return newest;
}

/** Mark a game's crash as acknowledged so the banner won't re-appear until a newer crash occurs. */
export async function ackCrash(ctx: common.Context | undefined, info: CrashInfo): Promise<void> {
  if (!ctx) return;
  try {
    const p = await preferences.getPreferences(ctx, 'library');
    let ackMap: Record<string, number> = {};
    try {
      ackMap = JSON.parse(p.getSync(PREF_CRASH_ACK, '{}') as string) as Record<string, number>;
    } catch (_e) {
      ackMap = {};
    }
    ackMap[info.titleId] = Math.max(info.mtimeMs, Date.now());
    p.putSync(PREF_CRASH_ACK, JSON.stringify(ackMap));
    await p.flush();
  } catch (_e) {
    // non-fatal
  }
}

function writeTextFile(path: string, content: string): number {
  const f = fs.openSync(path, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
  try {
    fs.writeSync(f.fd, content);
  } finally {
    fs.closeSync(f);
  }
  try {
    return fs.statSync(path).size;
  } catch (_e) {
    return content.length;
  }
}

function safeCopy(src: string, dst: string): number {
  try {
    if (fs.statSync(src).size <= 0) return 0;
    fs.copyFileSync(src, dst);
    return fs.statSync(dst).size;
  } catch (_e) {
    return 0;
  }
}

/**
 * Create an on-device diagnostic folder + standard .nxreport.zip archive.
 * Compatible with both PC `nxreport pull` (folder) and standalone no-PC export/upload (.zip).
 */
export async function createDiagnosticBundle(
  ctx: common.Context,
  opts: ReportOptions
): Promise<ReportResult> {
  const filesDir: string = ctx.filesDir;
  const tid: string = opts.titleId;
  if (filesDir.length === 0 || !/^[0-9A-Fa-f]{16}$/.test(tid)) {
    return {
      ok: false, folderPath: '', zipPath: '', zipBytes: 0,
      saveFiles: 0, shaderFiles: 0, error: '无效的游戏 Title ID'
    };
  }
  const gameDir: string = `${filesDir}/games/${tid}`;
  const reportsRoot: string = `${gameDir}/reports`;
  const stamp: number = Date.now();
  const dir: string = `${reportsRoot}/${stamp}`;
  const ingameDir: string = `${dir}/ingame`;
  const zipPath: string = `${reportsRoot}/${tid}-${stamp}.nxreport.zip`;

  try {
    try { fs.mkdirSync(reportsRoot); } catch (_e) { /* exists */ }
    fs.mkdirSync(dir);
    fs.mkdirSync(ingameDir);

    if (opts.inGame) {
      try { dmhost.flushInput(); } catch (_e) { /* ok */ }
    }

    let frame: number = 0;
    let fpsJson: string = '';
    try { frame = dmhost.frameNumber() as number; } catch (_e) { frame = 0; }
    try { fpsJson = JSON.stringify(dmhost.getFps()); } catch (_e) { fpsJson = ''; }

    const manifestFiles: Record<string, ManifestFileMeta> = {};
    let saveFiles: number = 0;
    let saveMember: string = '';
    if (opts.includeSave) {
      try {
        const savePath: string = `${ingameDir}/save.nxsave`;
        saveFiles = packSave(saveDir(filesDir, tid), savePath, tid, (_p: SaveProgress) => {});
        const sz: number = fs.statSync(savePath).size;
        if (sz > 0) {
          saveMember = 'ingame/save.nxsave';
          manifestFiles[saveMember] = { bytes: sz };
          // Also place a copy at report root for legacy `nxreport pull` compatibility
          safeCopy(savePath, `${dir}/save.nxsave`);
        }
      } catch (_e) {
        saveFiles = 0;
      }
    }

    const diagFiles: string[] = [
      'crash.txt', 'crash_last.txt', 'host.log', 'host_prev.log', 'log.txt',
      'session_events.ndjson', 'env.txt', 'nx2a-data.json', 'profile.tsv', 'input.keys'
    ];
    for (const name of diagFiles) {
      const sz = safeCopy(`${gameDir}/${name}`, `${ingameDir}/${name}`);
      if (sz > 0) {
        manifestFiles[`ingame/${name}`] = { bytes: sz };
        safeCopy(`${gameDir}/${name}`, `${dir}/${name}`);
      }
    }

    // Include recent in-memory ring logs (especially useful if host.log wasn't flushed yet)
    const ringLogs: string[] = readRecentLogs(false, 256);
    if (ringLogs.length > 0) {
      const sz = writeTextFile(`${ingameDir}/recent_ring.log`, ringLogs.join('\n') + '\n');
      manifestFiles['ingame/recent_ring.log'] = { bytes: sz };
    }

    // Optional runtime captured_shaders/*.bin (capped at 50 files / 8 MB)
    let shaderFiles: number = 0;
    if (opts.includeShaders) {
      const shSrc: string = `${gameDir}/captured_shaders`;
      try {
        const shNames: string[] = fs.listFileSync(shSrc);
        if (shNames.length > 0) {
          const shDst: string = `${ingameDir}/captured_shaders`;
          fs.mkdirSync(shDst);
          let shBytes: number = 0;
          for (const sn of shNames) {
            if (!sn.endsWith('.bin') || shaderFiles >= 50 || shBytes >= 8 * 1024 * 1024) break;
            const sz = safeCopy(`${shSrc}/${sn}`, `${shDst}/${sn}`);
            if (sz > 0) {
              shBytes += sz;
              shaderFiles++;
              manifestFiles[`ingame/captured_shaders/${sn}`] = { bytes: sz };
            }
          }
        }
      } catch (_e) {
        // no captured shaders
      }
    }

    // Optional frame-history export: wait for native dumpFrames() worker to write frames.json
    // before zipping, so recent gameplay timeline frames are never truncated mid-export.
    // Move the 184 MB raw ring.rgba to a sibling file if present so the uploaded .zip stays ~5 MB.
    if (opts.inGame && opts.includeFrames) {
      const framesDir: string = `${dir}/frames`;
      try { fs.mkdirSync(framesDir); } catch (_e) { /* exists */ }
      try {
        dmhost.dumpFrames(framesDir);
        const doneFile: string = `${framesDir}/frames.json`;
        const deadline: number = Date.now() + 4500;
        while (Date.now() < deadline) {
          let ready: boolean = false;
          try { ready = fs.accessSync(doneFile); } catch (_e) { ready = false; }
          if (ready) break;
          await new Promise<void>((resolve: () => void) => {
            setTimeout(() => resolve(), 50);
          });
        }
        const ringFile: string = `${framesDir}/ring.rgba`;
        try {
          if (fs.accessSync(ringFile)) {
            fs.renameSync(ringFile, `${dir}_ring.rgba`);
          }
        } catch (_e) { /* optional */ }
      } catch (_e) { /* ok */ }
    }

    const bi: BuildInfo = getBuildInfo();
    const state: StateJson = {
      title: tid,
      name: opts.gameName,
      when: stamp,
      saveFiles: saveFiles,
      shaderFiles: shaderFiles,
      fps: fpsJson,
      frame: frame,
      category: opts.category,
      note: opts.note,
      inGame: opts.inGame,
      deviceModel: bi.deviceModel,
      osFullName: bi.osFullName,
      versionName: bi.versionName,
      versionCode: bi.versionCode,
      gitSha: bi.gitSha
    };
    const stateStr: string = JSON.stringify(state, null, 2);
    const stateSz: number = writeTextFile(`${ingameDir}/state.json`, stateStr);
    manifestFiles['ingame/state.json'] = { bytes: stateSz };

    const manifest: OnDeviceManifest = {
      format: 'nxohos.nxreport.v1',
      created: new Date(stamp).toISOString(),
      trigger: opts.inGame ? 'in-game' : 'library-diag',
      title: tid,
      name: opts.gameName,
      category: opts.category,
      note: opts.note,
      deviceModel: bi.deviceModel,
      osFullName: bi.osFullName,
      versionName: bi.versionName,
      versionCode: bi.versionCode,
      gitSha: bi.gitSha,
      save: saveMember,
      files: manifestFiles
    };
    writeTextFile(`${dir}/manifest.json`, JSON.stringify(manifest, null, 2));
    // Write root state.json last as `nxreport pull` completeness marker
    writeTextFile(`${dir}/state.json`, stateStr);

    // Compress into .nxreport.zip using native zlib (off-UI C++ implementation)
    let zipBytes: number = 0;
    try {
      const zOpts: zlib.Options = {
        level: zlib.CompressLevel.COMPRESS_LEVEL_DEFAULT_COMPRESSION,
        memLevel: zlib.MemLevel.MEM_LEVEL_DEFAULT,
        strategy: zlib.CompressStrategy.COMPRESS_STRATEGY_DEFAULT_STRATEGY
      };
      await zlib.compressFile(dir, zipPath, zOpts);
      zipBytes = fs.statSync(zipPath).size;
    } catch (ze) {
      dmhost.log(`diag: zlib.compressFile failed: ${ze instanceof Error ? ze.message : JSON.stringify(ze)}`);
    }

    dmhost.log(`report: ${dir} (zip=${zipBytes} B, save=${saveFiles}, shaders=${shaderFiles})`);
    return {
      ok: true,
      folderPath: dir,
      zipPath: zipBytes > 0 ? zipPath : '',
      zipBytes: zipBytes,
      saveFiles: saveFiles,
      shaderFiles: shaderFiles,
      error: ''
    };
  } catch (e) {
    const msg: string = e instanceof Error ? e.message : JSON.stringify(e);
    dmhost.log(`report failed: ${msg}`);
    return {
      ok: false, folderPath: '', zipPath: '', zipBytes: 0,
      saveFiles: 0, shaderFiles: 0, error: msg
    };
  }
}

/** Export a .nxreport.zip to user-chosen location via system DocumentViewPicker.save(). */
export async function exportReportWithPicker(
  ctx: common.Context,
  zipPath: string,
  titleId: string,
  gameName: string
): Promise<boolean> {
  if (zipPath.length === 0) return false;
  const d = new Date();
  const stamp: string = `${d.getFullYear()}${String(d.getMonth() + 1).padStart(2, '0')}${String(d.getDate()).padStart(2, '0')}`;
  const safe: string = (gameName.length > 0 ? gameName : titleId).replace(/[\\/:*?"<>|]/g, '_').substring(0, 32);
  const opt = new picker.DocumentSaveOptions();
  opt.newFileNames = [`nxreport-${safe}-${stamp}.zip`];
  opt.fileSuffixChoices = ['.zip'];
  const viewPicker = new picker.DocumentViewPicker(ctx);
  const uris: string[] = await viewPicker.save(opt);
  if (!uris || uris.length === 0) return false;

  const src = fs.openSync(zipPath, fs.OpenMode.READ_ONLY);
  const dst = fs.openSync(uris[0], fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
  try {
    const chunk = new ArrayBuffer(256 * 1024);
    for (;;) {
      const got: number = fs.readSync(src.fd, chunk);
      if (got <= 0) break;
      fs.writeSync(dst.fd, chunk.slice(0, got));
    }
    return true;
  } finally {
    fs.closeSync(src);
    fs.closeSync(dst);
  }
}

/** Resolve configured upload endpoint: opt-in/default cloud relay first, else LAN pack_server. */
export async function resolveUploadEndpoint(ctx: common.Context): Promise<string> {
  try {
    const lib = await preferences.getPreferences(ctx, 'library');
    const hasRelayKey: boolean = lib.hasSync(PREF_DIAG_RELAY);
    const relay: string = (lib.getSync(PREF_DIAG_RELAY, hasRelayKey ? '' : DEFAULT_DIAG_RELAY) as string).trim();
    if (relay.length > 0) return relay.replace(/\/+$/, '') + '/report';
    const lan: string = (lib.getSync(PREF_SOURCE, '') as string).trim();
    if (lan.length > 0) return normalizeSource(lan) + '/report';
  } catch (_e) {
    return DEFAULT_DIAG_RELAY + '/report';
  }
  return '';
}

async function postReportOnce(
  endpoint: string,
  payload: ArrayBuffer,
  titleId: string,
  category: string
): Promise<UploadResult> {
  const req = http.createHttp();
  try {
    const resp = await req.request(endpoint, {
      method: http.RequestMethod.POST,
      header: {
        'Content-Type': 'application/zip',
        'X-NX-Title': titleId,
        'X-NX-Category': encodeURIComponent(category)
      },
      extraData: payload,
      expectDataType: http.HttpDataType.STRING,
      connectTimeout: 10000,
      readTimeout: 30000
    });
    if (resp.responseCode >= 200 && resp.responseCode < 300 && typeof resp.result === 'string') {
      const parsed = JSON.parse(resp.result as string) as Record<string, Object>;
      const code = typeof parsed['code'] === 'string' ? parsed['code'] as string : '';
      dmhost.log(`diag upload ok: ${code} -> ${endpoint}`);
      return { ok: true, code: code, endpoint: endpoint, error: '' };
    }
    const errHttp = `HTTP ${resp.responseCode}`;
    dmhost.log(`diag upload failed: ${errHttp} -> ${endpoint}`);
    return { ok: false, code: '', endpoint: endpoint, error: errHttp };
  } catch (e) {
    const errMsg = e instanceof Error ? e.message : JSON.stringify(e);
    dmhost.log(`diag upload error: ${errMsg} -> ${endpoint}`);
    return { ok: false, code: '', endpoint: endpoint, error: errMsg };
  } finally {
    req.destroy();
  }
}

/**
 * User-initiated upload of .nxreport.zip to LAN pack_server or opt-in cloud relay.
 * NEVER called automatically without explicit user tap. Returns short code (e.g. D-ABCD).
 */
export async function uploadReportBundle(
  ctx: common.Context,
  zipPath: string,
  titleId: string,
  category: string
): Promise<UploadResult> {
  const endpoint: string = await resolveUploadEndpoint(ctx);
  if (endpoint.length === 0) {
    return { ok: false, code: '', endpoint: '', error: '未配置局域网 pack_server 或诊断中继地址（请在「设置」中配置）' };
  }
  if (zipPath.length === 0) {
    return { ok: false, code: '', endpoint: endpoint, error: '诊断压缩包未生成' };
  }
  let payload: ArrayBuffer;
  try {
    const sz: number = fs.statSync(zipPath).size;
    if (sz <= 0 || sz > 24 * 1024 * 1024) {
      return { ok: false, code: '', endpoint: endpoint, error: `压缩包大小超出上传上限 (${Math.round(sz / 1024)} KB)` };
    }
    payload = new ArrayBuffer(sz);
    const f = fs.openSync(zipPath, fs.OpenMode.READ_ONLY);
    try {
      let off: number = 0;
      while (off < sz) {
        const got: number = fs.readSync(f.fd, payload, { offset: off, length: sz - off });
        if (got <= 0) break;
        off += got;
      }
    } finally {
      fs.closeSync(f);
    }
  } catch (e) {
    return { ok: false, code: '', endpoint: endpoint, error: `读取压缩包失败: ${e instanceof Error ? e.message : JSON.stringify(e)}` };
  }

  const candidates: string[] = [endpoint];
  if (endpoint.startsWith('https://')) {
    candidates.push('http://' + endpoint.slice('https://'.length));
  }
  let lastRes: UploadResult = { ok: false, code: '', endpoint: endpoint, error: '未知错误' };
  for (const url of candidates) {
    lastRes = await postReportOnce(url, payload, titleId, category);
    if (lastRes.ok) return lastRes;
  }
  return lastRes;
}

/** Build a ready-to-paste GitHub Issue diagnostic summary string. */
export function formatIssueTemplate(
  titleId: string,
  gameName: string,
  category: string,
  note: string,
  diagCode: string
): string {
  const bi: BuildInfo = getBuildInfo();
  const st: DiagStats = readDiagStats();
  const reds: string[] = readRecentLogs(true, 6);
  const lines: string[] = [
    `### nx2ohos 问题反馈`,
    `- **诊断码**: ${diagCode.length > 0 ? diagCode : '（本地导出 .zip）'}`,
    `- **游戏**: ${gameName} (\`${titleId}\`)`,
    `- **问题类型**: ${category}`,
    `- **应用版本**: ${bi.versionName} (${bi.versionCode}) / git \`${bi.gitSha}\``,
    `- **设备 / 系统**: ${bi.deviceModel} / ${bi.osFullName}`,
    `- **运行时读数**: ${st.fpsNow} fps (10s avg ${st.fpsAvg10}), shader ${st.shaderHit}/${st.shaderHit + st.shaderMiss} (miss ${st.shaderMiss}), RSS ${st.rssMb} MB, [RED] ${st.redCount}`
  ];
  if (note.trim().length > 0) {
    lines.push(`- **复现描述**: ${note.trim()}`);
  }
  if (reds.length > 0) {
    lines.push('', '**最近 [RED] 日志**:', '```');
    for (const r of reds) lines.push(r);
    lines.push('```');
  }
  return lines.join('\n');
}

/** List local diagnostic reports saved under files/games/<titleId>/reports/. */
export function listLocalReports(filesDir: string): LocalReportEntry[] {
  const out: LocalReportEntry[] = [];
  const gamesRoot: string = `${filesDir}/games`;
  let tids: string[] = [];
  try { tids = fs.listFileSync(gamesRoot); } catch (_e) { return out; }

  for (const tid of tids) {
    if (!/^[0-9A-Fa-f]{16}$/.test(tid)) continue;
    const gdir: string = `${gamesRoot}/${tid}`;
    const gname: string = readGameDisplayName(gdir, tid);
    const rdir: string = `${gdir}/reports`;
    let items: string[] = [];
    try { items = fs.listFileSync(rdir); } catch (_e) { continue; }
    for (const name of items) {
      if (!/^\d+$/.test(name)) continue;
      const folder: string = `${rdir}/${name}`;
      const zipPath: string = `${rdir}/${tid}-${name}.nxreport.zip`;
      let zipBytes: number = 0;
      try { zipBytes = fs.statSync(zipPath).size; } catch (_e) { zipBytes = 0; }
      let cat: string = '';
      let note: string = '';
      try {
        const st = JSON.parse(fs.readTextSync(`${folder}/state.json`)) as Record<string, Object>;
        if (typeof st['category'] === 'string') cat = st['category'] as string;
        if (typeof st['note'] === 'string') note = st['note'] as string;
      } catch (_e) {
        // partial or legacy report
      }
      out.push({
        titleId: tid,
        gameName: gname,
        id: name,
        folderPath: folder,
        zipPath: zipBytes > 0 ? zipPath : '',
        bytes: zipBytes,
        whenMs: parseInt(name),
        category: cat,
        note: note
      });
    }
  }
  out.sort((a: LocalReportEntry, b: LocalReportEntry): number => b.whenMs - a.whenMs);
  return out;
}
