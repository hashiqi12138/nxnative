import { AbilityConstant, UIAbility, Want, appRecovery } from '@kit.AbilityKit';
import { hilog, hiAppEvent } from '@kit.PerformanceAnalysisKit';
import { window } from '@kit.ArkUI';
import { fileIo as fs } from '@kit.CoreFileKit';
import { http } from '@kit.NetworkKit';
import { packSave, importSave, saveDir, backupDir, readSaveHeader, saveSize, SaveProgress } from '../pages/SaveData';
import { KEY_LAST_EXITED_TITLE, KEY_LAST_RESTART_AT } from '../common/ExitFlow';

/** What an agent command leaves behind for the PC side to read (files/games/<title>/.nx2a-diag.json). */
interface DiagMarker {
  cmd: string;
  title: string;
  seq: string;
  when: number;
  ok: boolean;
  error: string;
  file: string;
  files: number;
  bytes: number;
}

export default class EntryAbility extends UIAbility {
  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(0x0000, 'dmhost', 'Ability onCreate');
    try {
      appRecovery.enableAppRecovery(
        appRecovery.RestartFlag.ALWAYS_RESTART,
        appRecovery.SaveOccasionFlag.SAVE_WHEN_ERROR,
        appRecovery.SaveModeFlag.SAVE_WITH_FILE
      );
    } catch (e) {
      hilog.warn(0x0000, 'dmhost', 'enableAppRecovery skipped');
    }
    this.installFaultWatcher();
    this.recordRestartState(want);
    this.runAgentCommand(want);
  }

  /** Capture system-level APP_CRASH / APP_FREEZE events (even if DFX/driver hijacked signals) into readable sandbox files. */
  private installFaultWatcher(): void {
    const files = this.context.filesDir;
    try {
      hiAppEvent.addWatcher({
        name: 'nxohos_fault_watcher',
        appEventFilters: [{
          domain: hiAppEvent.domain.OS,
          names: [hiAppEvent.event.APP_CRASH, hiAppEvent.event.APP_FREEZE, hiAppEvent.event.RESOURCE_OVERLIMIT]
        }],
        onReceive: (domain: string, appEventGroups: Array<hiAppEvent.AppEventGroup>) => {
          try {
            const payload = JSON.stringify({
              capturedAt: Date.now(),
              domain,
              groups: appEventGroups
            }, null, 2);
            const writeText = (dst: string, text: string): void => {
              const fd = fs.openSync(dst, fs.OpenMode.CREATE | fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC);
              try {
                fs.writeSync(fd.fd, text);
              } finally {
                fs.closeSync(fd);
              }
            };
            writeText(`${files}/fault_ohos.json`, payload);
            try {
              for (const g of appEventGroups) {
                for (const ev of (g.appEventInfos ?? [])) {
                  const extLogs = ev.params?.['external_log'] as Array<string> | undefined;
                  if (extLogs && extLogs.length > 0 && fs.accessSync(extLogs[0])) {
                    const detail = fs.readTextSync(extLogs[0]);
                    writeText(`${files}/fault_ohos_detail.txt`, detail.slice(0, 65536));
                  }
                }
              }
            } catch (_) {
            }
            const ltPath = `${files}/last_title.txt`;
            if (fs.accessSync(ltPath)) {
              const tid = fs.readTextSync(ltPath).trim();
              if (tid.length > 0 && !tid.includes('/')) {
                const gameDir = `${files}/games/${tid}`;
                if (fs.accessSync(gameDir)) {
                  writeText(`${gameDir}/fault_ohos.json`, payload);
                }
              }
            }
            hilog.info(0x0000, 'dmhost', 'hiAppEvent captured %{public}d fault group(s)', appEventGroups.length);
          } catch (err) {
            hilog.warn(0x0000, 'dmhost', 'hiAppEvent persist failed: %{public}s', JSON.stringify(err));
          }
        }
      });
    } catch (err) {
      hilog.warn(0x0000, 'dmhost', 'hiAppEvent.addWatcher failed: %{public}s', JSON.stringify(err));
    }
  }

  /** Capture restartApp handoff params so LibraryPage focuses the exited title and ExitFlow tracks the 3s cooldown. */
  private recordRestartState(want: Want): void {
    const params = want.parameters;
    let restartedAt: number = Date.now();
    let lastTitle: string = '';
    if (params) {
      const fromExit = params['nx2a.fromGameExit'];
      const t = params['nx2a.lastTitle'];
      const ts = params['nx2a.restartedAt'];
      if (typeof ts === 'number' && ts > 0) restartedAt = ts;
      if (fromExit === true && typeof t === 'string' && t.length > 0) lastTitle = t;
    }
    AppStorage.setOrCreate(KEY_LAST_RESTART_AT, restartedAt);
    if (lastTitle.length > 0) {
      AppStorage.setOrCreate(KEY_LAST_EXITED_TITLE, lastTitle);
      hilog.info(0x0000, 'dmhost', 'Ability onCreate: returned from game %{public}s', lastTitle);
    }
  }

  /**
   * A second `aa start` on a running app lands here, not in onCreate. The save is only reachable from
   * inside the app (files/save is 0700), so this is the one door the PC side has: the command copies a
   * save into the shared games folder, or restores one from it, and writes a marker nobody has to parse
   * a screen for.
   */
  onNewWant(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(0x0000, 'dmhost', 'Ability onNewWant');
    this.runAgentCommand(want);
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    const win: window.Window = windowStage.getMainWindowSync();
    win.setWindowLayoutFullScreen(true).catch((e: Error) => hilog.error(0x0000, 'dmhost', 'full screen: %{public}s', e.message));
    win.setWindowKeepScreenOn(true).catch((e: Error) => hilog.error(0x0000, 'dmhost', 'keep screen on: %{public}s', e.message));
    try { win.setWindowBackgroundColor('#000000'); } catch (e) { hilog.error(0x0000, 'dmhost', 'bg color failed'); }
    // the surface's rotation is the module's (landscape in module.json5); the game draws into it unrotated
    //
    // The library is the entry point (S2), not the game page: a player who opens the app sees their games and picks
    // one. LibraryPage hands the chosen title to pages/Index (preferences 'library'/'launchTitle'), and Index owns
    // the XComponent surface and the native lifecycle. Loading Index here left the whole designed library - the
    // cards, the top bar, the import panel, the detail sheet - unreachable: nothing ever navigated to it.
    windowStage.loadContent('pages/LibraryPage', (err) => {
      if (err.code) hilog.error(0x0000, 'dmhost', 'loadContent: %{public}s', JSON.stringify(err));
    });
  }

  /** Read `nx2a.cmd`, `nx2a.title`, `nx2a.seq`, `nx2a.url` from the want. No command = a normal launch. */
  private runAgentCommand(want: Want): void {
    const params = want.parameters;
    if (!params) return;
    const cmd = params['nx2a.cmd'];
    if (typeof cmd !== 'string' || cmd.length === 0) return;
    const title = typeof params['nx2a.title'] === 'string' ? params['nx2a.title'] as string : '';
    const seq = typeof params['nx2a.seq'] === 'string' ? params['nx2a.seq'] as string : '';
    const url = typeof params['nx2a.url'] === 'string' ? params['nx2a.url'] as string : '';
    // after the lifecycle call returns: a cold start still draws, and the PC side does not race the marker
    setTimeout(() => this.agentCommand(cmd as string, title, seq, url), 50);
  }

  private async agentCommand(cmd: string, title: string, seq: string, url: string): Promise<void> {
    const files: string = this.context.filesDir;
    const dir: string = `${files}/games/${title}`;
    const marker: DiagMarker = {
      cmd: cmd, title: title, seq: seq, when: Date.now(), ok: false,
      error: '', file: '', files: 0, bytes: 0,
    };
    if (!/^[0-9A-Fa-f]{16}$/.test(title)) {
      marker.error = `bad title ${JSON.stringify(title)}`;
      this.writeMarker(dir, marker);
      return;
    }
    try {
      if (cmd === 'export-save') {
        const root: string = saveDir(files, title);
        marker.bytes = saveSize(root);
        marker.file = `${dir}/diag-save.nxsave`;
        try { fs.unlinkSync(marker.file); } catch (e) { /* first export */ }
        marker.files = packSave(root, marker.file, title, (_p: SaveProgress) => {});
        marker.ok = true;
      } else if (cmd === 'import-save') {
        // The shell cannot write into the app sandbox (SELinux), so the file comes over HTTP from the
        // PC that asked for the restore. A local path is still accepted when a debug build has put one
        // there by other means.
        const src: string = url.length > 0
          ? await this.download(url, `${dir}/diag-restore.nxsave`)
          : `${dir}/diag-restore.nxsave`;
        const info = readSaveHeader(src);                 // throws with the reason when it is not a save
        if (info.title !== title) throw new Error(`this is ${info.title}'s save, not ${title}'s`);
        marker.files = importSave(src, saveDir(files, title), title, backupDir(files, title),
                                  (_p: SaveProgress) => {});
        marker.file = src;
        marker.bytes = info.tarSize;
        marker.ok = true;
      } else if (cmd === 'dump-frames') {
        // The live game's page owns the native capture; EntryAbility only leaves the request. Index
        // checks it once a second and calls dumpFrames; frames.json in `file` marks completion.
        const rep: string = `${dir}/reports/${Date.now()}`;
        const framesDir: string = `${rep}/frames`;
        try { fs.mkdirSync(`${dir}/reports`); } catch (e) { /* exists */ }
        fs.mkdirSync(rep);
        fs.mkdirSync(framesDir);
        const req: string = `${dir}/frames-request.json`;
        const f = fs.openSync(req, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
        try { fs.writeSync(f.fd, JSON.stringify({ dir: framesDir, seq: seq })); } finally { fs.closeSync(f); }
        marker.file = framesDir;
        marker.ok = true;
      } else if (cmd === 'import-replay') {
        // The input timeline the host recorded as DM_KEYS steps. front_ohos.c uses replay.keys for the
        // next launch only, then renames it, so a normal start is not the replay again.
        if (url.length === 0) throw new Error('import-replay needs nx2a.url');
        marker.file = await this.download(url, `${dir}/replay.keys`);
        marker.bytes = fs.statSync(marker.file).size;
        marker.ok = true;
      } else {
        marker.error = `unknown command ${cmd}`;
      }
    } catch (e) {
      marker.error = e instanceof Error ? e.message : JSON.stringify(e);
    }
    this.writeMarker(dir, marker);
  }

  /** Fetch a file into the app's own directory. The PC serves one file for one restore, then stops. */
  private async download(url: string, dest: string): Promise<string> {
    const req = http.createHttp();
    try {
      const resp = await req.request(url, {
        method: http.RequestMethod.GET,
        expectDataType: http.HttpDataType.ARRAY_BUFFER,
        connectTimeout: 15000,
        readTimeout: 60000,
      });
      if (resp.responseCode !== 200) {
        throw new Error(`download failed: HTTP ${resp.responseCode}`);
      }
      const f = fs.openSync(dest, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
      try {
        if (resp.result instanceof ArrayBuffer && resp.result.byteLength > 0) {
          fs.writeSync(f.fd, resp.result as ArrayBuffer);
        }
      } finally {
        fs.closeSync(f);
      }
      return dest;
    } finally {
      req.destroy();
    }
  }

  /** Write the marker where the shell can read it. games/ is 0777; files/save is 0700 and stays private. */
  private writeMarker(dir: string, marker: DiagMarker): void {
    try {
      fs.mkdirSync(dir);
    } catch (e) {
      // exists (the normal case: the game was imported)
    }
    try {
      const f = fs.openSync(`${dir}/.nx2a-diag.json`,
                            fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
      try {
        fs.writeSync(f.fd, JSON.stringify(marker));
      } finally {
        fs.closeSync(f);
      }
      hilog.info(0x0000, 'dmhost', 'agent command %{public}s: ok=%{public}s %{public}s',
                 marker.cmd, marker.ok ? 'true' : 'false', marker.error);
    } catch (e) {
      hilog.error(0x0000, 'dmhost', 'agent command marker failed: %{public}s',
                  e instanceof Error ? e.message : JSON.stringify(e));
    }
  }
}
