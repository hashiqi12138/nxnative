import dmhost from 'libdmhost.so';
/*
 * SettingsPage.ets - the product's settings (P1.6).
 *
 * The rule this page follows: every row here is wired to something that actually happens. Render scale, frame
 * caps and vsync are absent because the host reads those from a per-game profile at build time, not at runtime;
 * a toggle that changes nothing would be worse than no toggle.
 *
 * Its most important job is not a setting at all: it is the discoverable way into the pad layout editor, which
 * until now could only be reached by holding a virtual button for 800 ms - a gesture nobody finds.
 *
 * The pad's opacity and size live in the same preferences the editor writes ('opacity', 'scale'), so the two
 * screens cannot disagree.
 */

import { Bg, Surface, Control, Text as TextToken, Semantic, Space, Font, Radius, Size, Motion, Z } from '../theme/Tokens';
import { util } from '@kit.ArkTS';
import { humanSize, gamesSize, cacheSize, clearCache, listGameNames, GameEntry } from './GameLibrary';
import { listSaves, restoreBackup, SaveEntry } from './SaveData';
import { runSaveSelfTest, SelfTestResult } from './SaveSelfTest';
import { listInputDevices, DeviceRow, PAD_KEY_CANDIDATES, PadKeyMap } from './ControllerProbe';
import { loadControllerConfig, listManagedDevices, countGamepads, ControllerConfig } from '../common/ControllerManager';
import { preferences } from '@kit.ArkData';
import { PREF_SOURCE, normalizeSource } from './RemoteLibrary';
import {
  SYS_LANG_OPTIONS,
  SYS_LANG_DEFAULT,
  SYS_LANG_KEY,
  SysLangOption,
  isSysLang,
  sysLangLabel,
  applySysLangToAllGames
} from '../common/SysLang';
import {
  BuildInfo,
  LocalReportEntry,
  PREF_DIAG_RELAY,
  DEFAULT_DIAG_RELAY,
  getBuildInfo,
  readRecentLogs,
  copyToClipboard,
  listLocalReports,
  exportReportWithPicker
} from '../common/DiagReport';
import { router } from '@kit.ArkUI';
import { common } from '@kit.AbilityKit';
import { fileIo as fs } from '@kit.CoreFileKit';
import { ConfirmDialog } from '../components/ConfirmDialog';
import {
  UpdateRelease,
  ChangelogSection,
  ChangelogRelease,
  RELEASES_PAGE_URL,
  checkForAppUpdate,
  dismissUpdateVersion,
  fetchReleaseHistory,
  normalizeVersion,
  openUpdateLink
} from '../common/AppUpdater';
import { UpdateModal } from '../components/UpdateBanner';

/**
 * The pad's preferences are per game ('pad_<titleId>'): a layout that suits a 2D platformer does not suit a game
 * whose right stick is the camera. The settings page edits the layout of the game that is installed - the one a
 * player would be adjusting for - and falls back to the pack's profile layout when there is none.
 */
const PREF_NAME: string = 'pad';
const PREF_LIBRARY: string = 'library';   // the app-wide store: the remote source (P3.3)
const PREF_OPACITY: string = 'opacity';
const PREF_SCALE: string = 'scale';

interface ChangelogFile {
  releases: ChangelogRelease[];
}

@Entry
@Component
export struct SettingsPage {
  @State padOpacity: number = 1.0;
  @State padScale: number = 1.0;
  @State audioVolume: number = 100;
  @State audioMuted: boolean = false;
  @State fpsDefaultVisible: boolean = true;
  @State aspectMode: string = 'stretch';
  @State opMode: string = 'auto';
  /** 系统语言: the Switch language code written to every game's env.txt as DM_LANG. */
  @State sysLang: string = SYS_LANG_DEFAULT;
  /** Bytes on disk; -1 when unavailable/unmeasured. */
  @State gamesBytes: number = -1;
  @State gamesMeasuring: boolean = false;
  @State cacheBytes: number = -1;
  @State busy: boolean = false;
  @State toast: string = '';
  @State confirmClear: boolean = false;
  // ---- P2.3: the save list ----
  @State saves: SaveEntry[] = [];
  @State savesLoaded: boolean = false;
  /** The title whose backup a confirm would restore, or ''. */
  @State pendingRestore: string = '';
  /** Taps on the version row: five run the save self test, three list the input devices. */
  private versionTaps: number = 0;
  @State selfTestLines: string[] = [];
  /** The controller probe's lines, shown after three taps on the version row. */
  @State padLines: string[] = [];
  /** Which group the nav has selected; the page shows all of them on a narrow screen. */
  @State group: number = 0;
  @State landscape: boolean = true;
  // P3.3: the library's remote source, as typed and as saved ('' = none)
  @State sourceText: string = '';
  @State sourceSaved: string = '';
  // P1/P2: Diagnostic Center state
  @State buildInfo: BuildInfo = getBuildInfo();
  @State relayText: string = '';
  @State relaySaved: string = '';
  @State diagLogs: string[] = [];
  @State diagLogsRedOnly: boolean = false;
  @State localReports: LocalReportEntry[] = [];
  @State changelog: ChangelogRelease[] = [];
  @State changelogOpen: boolean = false;
  @State changelogLoading: boolean = false;
  @State changelogError: string = '';
  @State changelogExpanded: string = '';
  @State connectedPadCount: number = 0;
  @State padFaceLayout: string = 'nintendo';
  @State updateChecking: boolean = false;
  @State updateStatusText: string = '';
  @State updateRelease: UpdateRelease | null = null;
  @State updateModalOpen: boolean = false;
  private toastTimer: number = -1;
  private prefs: preferences.Preferences | null = null;
  private contentScroller: Scroller = new Scroller();

  aboutToAppear(): void {
    this.loadPrefs();
    this.measure();
    this.refreshControllerSummary();
  }

  onPageShow(): void {
    this.refreshControllerSummary();
  }

  onBackPress(): boolean {
    if (this.updateModalOpen) { this.updateModalOpen = false; return true; }
    if (this.changelogOpen) { this.changelogOpen = false; return true; }
    if (this.confirmClear) { this.confirmClear = false; return true; }
    if (this.pendingRestore.length > 0) { this.pendingRestore = ''; return true; }
    return false;
  }

  private async loadBundledChangelogFallback(ctx: common.UIAbilityContext | undefined): Promise<ChangelogRelease[]> {
    if (ctx === undefined) return [];
    try {
      const raw: Uint8Array = await ctx.resourceManager.getRawFileContent('changelog.json');
      const jsonText: string = util.TextDecoder.create('utf-8').decodeToString(raw);
      const parsed = JSON.parse(jsonText) as ChangelogFile;
      if (parsed && Array.isArray(parsed.releases)) return parsed.releases;
    } catch (_e) {
      // Optional offline fallback rawfile
    }
    return [];
  }

  private pickDefaultExpandedRelease(releases: ChangelogRelease[]): string {
    if (releases.length === 0) return '';
    const curNorm: string = normalizeVersion(this.buildInfo.versionName);
    for (let i = 0; i < releases.length; i++) {
      if (normalizeVersion(releases[i].version) === curNorm) {
        return releases[i].version;
      }
    }
    return releases[0].version;
  }

  private openChangelog(forceRefresh: boolean): void {
    this.changelogOpen = true;
    if (this.changelogLoading) return;
    if (!forceRefresh && this.changelog.length > 0 && this.changelogError.length === 0) {
      if (this.changelogExpanded.length === 0) {
        this.changelogExpanded = this.pickDefaultExpandedRelease(this.changelog);
      }
      return;
    }
    this.changelogLoading = true;
    this.changelogError = '';
    const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext | undefined;
    fetchReleaseHistory(ctx, this.buildInfo.versionName, forceRefresh).then((res) => {
      this.changelogLoading = false;
      if (res.ok && res.releases.length > 0) {
        this.changelog = res.releases;
        this.changelogExpanded = this.pickDefaultExpandedRelease(res.releases);
        this.changelogError = '';
        return;
      }
      this.changelogError = res.error.length > 0 ? res.error : '拉取更新日志失败';
      if (this.changelog.length === 0) {
        this.loadBundledChangelogFallback(ctx).then((fallback: ChangelogRelease[]) => {
          if (fallback.length > 0) {
            this.changelog = fallback;
            this.changelogExpanded = this.pickDefaultExpandedRelease(fallback);
          }
        });
      }
    }).catch(() => {
      this.changelogLoading = false;
      this.changelogError = '拉取更新日志失败';
    });
  }

  private checkUpdateNow(): void {
    if (this.updateChecking) return;
    this.updateChecking = true;
    this.updateStatusText = '正在检查最新版本…';
    const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
    checkForAppUpdate(ctx, true).then((res) => {
      this.updateChecking = false;
      if (!res.ok) {
        this.updateStatusText = res.error.length > 0 ? res.error : '检查更新失败';
        this.showToast(this.updateStatusText);
        return;
      }
      if (res.hasUpdate && res.release !== null) {
        this.updateRelease = res.release;
        this.updateStatusText = `发现新版本 v${res.release.version}`;
        this.updateModalOpen = true;
      } else {
        this.updateRelease = null;
        this.updateStatusText = `当前已是最新版本 (v${res.currentVersion})`;
        this.showToast(this.updateStatusText);
      }
    }).catch(() => {
      this.updateChecking = false;
      this.updateStatusText = '检查更新失败，请稍后重试';
      this.showToast(this.updateStatusText);
    });
  }

  private async refreshControllerSummary(): Promise<void> {
    try {
      const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
      if (!ctx) return;
      const cfg: ControllerConfig = await loadControllerConfig(ctx);
      this.padFaceLayout = cfg.faceLayout;
      const devs = await listManagedDevices(cfg);
      this.connectedPadCount = countGamepads(devs, false);
    } catch (_e) {
      // ignore
    }
  }

  private async loadPrefs(): Promise<void> {
    try {
      const ctx = this.getUIContext().getHostContext();
      if (!ctx) return;
      // The same store Index.ets reads: 'pad_<titleId>' for the installed game.
      const name: string = PREF_NAME + '_' + this.currentTitleId(ctx.filesDir);
      this.prefs = await preferences.getPreferences(ctx, name);
      const op = this.prefs.getSync(PREF_OPACITY, 1.0) as number;
      const sc = this.prefs.getSync(PREF_SCALE, 1.0) as number;
      if (typeof op === 'number' && op > 0) this.padOpacity = op;
      if (typeof sc === 'number' && sc > 0) this.padScale = sc;
      // P3.3: the library's remote source. It belongs to the app rather than to a game (it lists every pack the
      // server holds), so it lives in its own store, not the per-title pad one.
      const lib = await preferences.getPreferences(ctx, PREF_LIBRARY);
      const src = lib.getSync(PREF_SOURCE, '') as string;
      if (typeof src === 'string' && src.length) { this.sourceSaved = src; this.sourceText = src; }
      const hasRelay = lib.hasSync(PREF_DIAG_RELAY);
      const relay = lib.getSync(PREF_DIAG_RELAY, hasRelay ? '' : DEFAULT_DIAG_RELAY) as string;
      if (typeof relay === 'string' && relay.length) { this.relaySaved = relay; this.relayText = relay; }
      this.buildInfo = getBuildInfo();
      this.localReports = listLocalReports(ctx.filesDir);
      const av = lib.getSync('audioVolume', 100) as number;
      const am = lib.getSync('audioMuted', false) as boolean;
      const fv = lib.getSync('fpsVisible', true) as boolean;
      const ar = lib.getSync('aspectMode', 'stretch') as string;
      const om = lib.getSync('opMode', 'auto') as string;
      const sl = lib.getSync(SYS_LANG_KEY, SYS_LANG_DEFAULT) as string;
      if (typeof sl === 'string' && isSysLang(sl)) this.sysLang = sl;
      if (typeof av === 'number') this.audioVolume = Math.max(0, Math.min(100, av));
      if (typeof am === 'boolean') this.audioMuted = am;
      if (typeof fv === 'boolean') this.fpsDefaultVisible = fv;
      if (typeof ar === 'string' && (ar === 'stretch' || ar === '16:9' || ar === '4:3' || ar === '21:9')) {
        this.aspectMode = ar;
      }
      if (typeof om === 'string' && (om === 'handheld' || om === 'docked' || om === 'auto')) {
        this.opMode = om;
      }
      dmhost.setAudioVolume(this.audioVolume);
      dmhost.setAudioMuted(this.audioMuted);
      dmhost.setOpMode(this.opMode === 'handheld' ? 0 : this.opMode === 'docked' ? 1 : -1);
    } catch (e) {
      // defaults stand
    }
  }

  /** Keep the typed address, normalized ('192.168.1.10' -> 'http://192.168.1.10:28899'), and say what was stored. */
  private async saveSource(): Promise<void> {
    try {
      const ctx = this.getUIContext().getHostContext();
      if (!ctx) return;
      const norm: string = normalizeSource(this.sourceText);
      const lib = await preferences.getPreferences(ctx, PREF_LIBRARY);
      lib.putSync(PREF_SOURCE, norm);
      await lib.flush();
      this.sourceSaved = norm;
      this.sourceText = norm;
      this.toast = norm.length ? ('游戏库来源已保存：' + norm) : '游戏库来源已清除';
    } catch (e) {
      this.toast = '保存失败：' + (e instanceof Error ? e.message : JSON.stringify(e));
    }
  }

  /** Save optional opt-in cloud diagnostic relay URL (empty = disabled, LAN pack_server only). */
  private async saveRelay(): Promise<void> {
    try {
      const ctx = this.getUIContext().getHostContext();
      if (!ctx) return;
      let norm: string = this.relayText.trim().replace(/\/+$/, '');
      if (norm.length > 0 && !/^https?:\/\//i.test(norm)) norm = 'https://' + norm;
      const lib = await preferences.getPreferences(ctx, PREF_LIBRARY);
      lib.putSync(PREF_DIAG_RELAY, norm);
      await lib.flush();
      this.relaySaved = norm;
      this.relayText = norm;
      this.showToast(norm.length ? ('诊断中继已保存：' + norm) : '诊断中继已清除（仅手动导出或局域网上传）');
    } catch (e) {
      this.showToast('保存失败：' + (e instanceof Error ? e.message : JSON.stringify(e)));
    }
  }

  private refreshDiagLogs(redOnly: boolean): void {
    this.diagLogsRedOnly = redOnly;
    this.diagLogs = readRecentLogs(redOnly, 60);
    if (this.diagLogs.length === 0) {
      this.showToast(redOnly ? '当前没有 [RED] 错误日志' : '当前运行尚无内存日志');
    }
  }

  private async copyBuildSummary(): Promise<void> {
    const b: BuildInfo = this.buildInfo;
    const text: string = `nx2ohos ${b.versionName} (${b.versionCode}) git:${b.gitSha}\nDevice: ${b.deviceModel}\nOS: ${b.osFullName}\nArch: ${b.arch}`;
    const ok: boolean = await copyToClipboard(text);
    this.showToast(ok ? '已复制设备与构建信息到剪贴板' : '复制失败');
  }

  private async exportLocalReport(entry: LocalReportEntry): Promise<void> {
    const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
    if (!ctx || entry.zipPath.length === 0) {
      this.showToast('该历史记录没有 .zip 压缩包（可使用 PC nxreport pull 收集）');
      return;
    }
    try {
      const ok: boolean = await exportReportWithPicker(ctx, entry.zipPath, entry.titleId, entry.gameName);
      if (ok) this.showToast('已导出诊断包');
    } catch (e) {
      this.showToast('导出失败：' + (e instanceof Error ? e.message : JSON.stringify(e)));
    }
  }

  private runSaveTestNow(): void {
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    if (this.saves.length === 0) {
      this.showToast('没有存档可测');
      return;
    }
    const titleId: string = this.saves[0].titleId;
    setTimeout(() => {
      const r: SelfTestResult = runSaveSelfTest(files, titleId);
      this.selfTestLines = r.lines;
      this.showToast(r.ok ? '存档自检通过' : '存档自检失败（见下方详情）');
    }, 40);
  }

  /** The installed game's title ID, or 'default' - the same rule Index.ets uses. */
  private currentTitleId(filesDir: string): string {
    try {
      const names: string[] = fs.listFileSync(filesDir + '/games');
      const tid: string | undefined = names.find((n: string): boolean => /^[0-9A-F]{16}$/.test(n));
      return tid !== undefined ? tid : 'default';
    } catch (e) {
      return 'default';
    }
  }

  private savePref(key: string, value: number): void {
    if (this.prefs === null) return;
    try {
      this.prefs.putSync(key, value);
      this.prefs.flush();
    } catch (e) {
      // a preference that cannot be written only costs the next launch
    }
  }

  private saveLibraryAudio(): void {
    dmhost.setAudioVolume(this.audioVolume);
    dmhost.setAudioMuted(this.audioMuted);
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return;
    preferences.getPreferences(ctx, PREF_LIBRARY).then((lib: preferences.Preferences) => {
      lib.putSync('audioVolume', this.audioVolume);
      lib.putSync('audioMuted', this.audioMuted);
      lib.flush();
    }).catch(() => {});
  }

  private saveHudDefault(on: boolean): void {
    this.fpsDefaultVisible = on;
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return;
    preferences.getPreferences(ctx, PREF_LIBRARY).then((lib: preferences.Preferences) => {
      lib.putSync('fpsVisible', on);
      lib.flush();
    }).catch(() => {});
  }

  private saveAspectMode(mode: string): void {
    this.aspectMode = mode;
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return;
    preferences.getPreferences(ctx, PREF_LIBRARY).then((lib: preferences.Preferences) => {
      lib.putSync('aspectMode', mode);
      lib.flush();
    }).catch(() => {});
  }

  private saveOpMode(mode: string): void {
    this.opMode = mode;
    dmhost.setOpMode(mode === 'handheld' ? 0 : mode === 'docked' ? 1 : -1);
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return;
    preferences.getPreferences(ctx, PREF_LIBRARY).then((lib: preferences.Preferences) => {
      lib.putSync('opMode', mode);
      lib.flush();
    }).catch(() => {});
  }

  /**
   * 系统语言: persist the choice, then rewrite DM_LANG in every installed game's env.txt right away.
   * The next time a game starts, front_ohos.c reads the env.txt and answers GetDesiredLanguage from it.
   */
  private async saveSysLang(value: string): Promise<void> {
    if (!isSysLang(value)) return;
    this.sysLang = value;
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return;
    try {
      const lib = await preferences.getPreferences(ctx, PREF_LIBRARY);
      lib.putSync(SYS_LANG_KEY, value);
      await lib.flush();
      const n: number = applySysLangToAllGames(ctx.filesDir, value);
      this.showToast(`系统语言：${sysLangLabel(value)} · 已写入 ${n} 个游戏`);
    } catch (e) {
      this.showToast('保存系统语言失败：' + (e instanceof Error ? e.message : JSON.stringify(e)));
    }
  }

  /**
   * Measure the sandbox in slices.
   *
   * The walk yields every few hundred files: 41k stat() calls on the UI thread trip HarmonyOS's
   * THREAD_BLOCK_3S watchdog, which force-exits the app - measured on this device, where opening settings killed
   * the process three seconds later.
   */
  private measure(): void {
    this.gamesBytes = -1;
    this.gamesMeasuring = true;
    this.cacheBytes = -1;
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    const cache: string = ctx?.cacheDir ?? '';
    this.cacheBytes = cacheSize(files, cache);
    gamesSize(files).then((n: number) => {
      this.gamesBytes = n;
      this.gamesMeasuring = false;
    }).catch((_e: Error) => {
      this.gamesBytes = -1;
      this.gamesMeasuring = false;
    });
    this.loadSaves(files);
  }

  /** The save list: one row per game that has one. Cheap - a save is a handful of files. */
  private loadSaves(files: string): void {
    this.savesLoaded = false;
    setTimeout(() => {
      // listGameNames, not listGames: this page needs the titles and their names, and listGames would walk
      // every game's whole tree for a size it never shows (41k files for a 14 GB pack, no yield, on the
      // UI thread - the reported hang). The cost here is two reads of nx2a-data.json per game.
      const games: GameEntry[] = listGameNames(files);
      const nameOf: (titleId: string) => string = (titleId: string): string => {
        const hit: GameEntry | undefined = games.find((g: GameEntry): boolean => g.titleId === titleId);
        return hit !== undefined ? hit.name : titleId;
      };
      this.saves = listSaves(files, nameOf);
      this.savesLoaded = true;
    }, 40);
  }

  /**
   * Five taps on the version row run the save container's round trip.
   *
   * The picker cannot be driven from a test on this device, so this is how the export/import pair is proven:
   * pack the live save, unpack it, compare every byte. Results go to the log and to a toast summary.
   */
  private onVersionTap(): void {
    this.versionTaps++;
    // Three taps list the input devices (P2.4: does a paired gamepad appear as 'joystick'?); five run the save
    // self test. The count resets at either, so the two probes cannot be confused.
    if (this.versionTaps === 3) {
      this.listDevices();
      return;
    }
    if (this.versionTaps < 5) return;
    this.versionTaps = 0;
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    if (this.saves.length === 0) {
      this.showToast('没有存档可测');
      return;
    }
    const titleId: string = this.saves[0].titleId;
    setTimeout(() => {
      const r: SelfTestResult = runSaveSelfTest(files, titleId);
      this.selfTestLines = r.lines;
      for (const l of r.lines) console.info('save self test: ' + l);
      this.showToast(r.ok ? '存档自检通过（见日志）' : '存档自检失败（见日志）');
    }, 40);
  }

  /**
   * List the attached input devices (P2.4).
   *
   * The product's controller support depends on one unknown: whether a paired gamepad reaches this app as a
   * 'joystick' device whose buttons arrive as key codes. This prints what the platform actually reports.
   */
  private listDevices(): void {
    this.versionTaps = 0;
    listInputDevices().then((rows: DeviceRow[]) => {
      const lines: string[] = [];
      if (rows.length === 0) {
        lines.push('没有检测到输入设备（或缺少读取权限）');
      } else {
        for (const r of rows) {
          const tag: string = r.isPad ? '  <- 手柄' : '';
          lines.push('#' + r.id + ' ' + r.name + ' [' + r.sources + ']' + tag);
        }
      }
      let pads: number = 0;
      for (const r of rows) {
        if (r.isPad) pads++;
      }
      if (rows.length > 0) {
        lines.push('共 ' + rows.length + ' 个设备，其中 ' + pads + ' 个手柄');
      }
      this.padLines = lines;
      for (const l of lines) console.info('pad probe: ' + l);
      this.showToast(pads > 0 ? '检测到手柄（见下方）' : '未检测到手柄');
    }).catch((e: Error) => {
      this.padLines = ['读取输入设备失败: ' + e.message];
      console.info('pad probe: failed ' + e.message);
    });
  }

  /** Put a game's save back from the backup an earlier import left. */
  private doRestore(): void {
    const titleId: string = this.pendingRestore;
    this.pendingRestore = '';
    if (titleId.length === 0) return;
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    const ok: boolean = restoreBackup(files, titleId);
    this.loadSaves(files);
    this.showToast(ok ? '已恢复上次导入前的存档' : '没有可恢复的备份');
  }

  private showToast(msg: string): void {
    this.toast = msg;
    if (this.toastTimer !== -1) clearTimeout(this.toastTimer);
    this.toastTimer = setTimeout(() => {
      this.toast = '';
      this.toastTimer = -1;
    }, 3000);
  }

  /** Open the pad editor: the game page reads this flag on load and turns edit mode on. */
  private openPadEditor(): void {
    this.savePref(PREF_OPACITY, this.padOpacity);
    this.savePref(PREF_SCALE, this.padScale);
    try {
      const ctx = this.getUIContext().getHostContext();
      if (ctx) {
        // A separate preferences file keeps the flag out of the pad's own keys.
        preferences.getPreferences(ctx, 'library').then((p: preferences.Preferences) => {
          p.putSync('editPadOnLoad', true);
          p.flush();
          router.pushUrl({ url: 'pages/Index' }).catch((e: Error) => {
            this.showToast('无法打开游戏页面');
          });
        }).catch((e: Error) => {
          this.showToast('无法打开游戏页面');
        });
      }
    } catch (e) {
      this.showToast('无法打开游戏页面');
    }
  }

  private doClear(): void {
    this.confirmClear = false;
    this.busy = true;
    const ctx = this.getUIContext().getHostContext();
    const cache: string = ctx?.cacheDir ?? '';
    setTimeout(() => {
      const freed: number = clearCache(cache);
      this.busy = false;
      this.cacheBytes = 0;
      this.showToast(freed > 0 ? `已清理 ${humanSize(freed)}` : '没有可清理的缓存');
    }, 80);
  }

  /** A label + value row. */
  @Builder
  infoRow(label: string, value: string, dim: boolean) {
    Row() {
      Text(label)
        .fontSize(Font.label)
        .fontColor(TextToken.secondary)
        .width(120)
        .textAlign(TextAlign.Start)
      Text(value)
        .fontSize(Font.label)
        .fontColor(dim ? TextToken.tertiary : TextToken.primary)
        .layoutWeight(1)
        .textAlign(TextAlign.End)
    }
    .width('100%')
    .padding({ top: Space.s2, bottom: Space.s2 })
  }

  /** A label + stepper row: what a gamepad can drive without a drag. */
  @Builder
  stepRow(label: string, value: string, onMinus: () => void, onPlus: () => void) {
    Row({ space: Space.s3 }) {
      Text(label)
        .fontSize(Font.label)
        .fontColor(TextToken.secondary)
        .width(120)
        .textAlign(TextAlign.Start)
      Button('−')
        .fontSize(Font.body)
        .fontColor(TextToken.primary)
        .backgroundColor('rgba(255,255,255,0.09)')
        .borderRadius(Radius.full)
        .width(40)
        .height(36)
        .onClick(onMinus)
      Text(value)
        .fontSize(Font.label)
        .fontColor(TextToken.primary)
        .layoutWeight(1)
        .textAlign(TextAlign.Center)
      Button('+')
        .fontSize(Font.body)
        .fontColor(TextToken.primary)
        .backgroundColor('rgba(255,255,255,0.09)')
        .borderRadius(Radius.full)
        .width(40)
        .height(36)
        .onClick(onPlus)
    }
    .width('100%')
    .padding({ top: Space.s2, bottom: Space.s2 })
  }

  /** A section heading. */
  @Builder
  heading(text: string) {
    Text(text)
      .fontSize(Font.title)
      .fontColor(TextToken.primary)
      .width('100%')
      .textAlign(TextAlign.Start)
      .margin({ top: Space.s4, bottom: Space.s2 })
  }

  @Builder
  railTab(idx: number, label: string) {
    Button(label)
      .fontSize(Font.label)
      .fontWeight(this.group === idx ? FontWeight.Bold : FontWeight.Regular)
      .fontColor(this.group === idx ? '#FFFFFF' : TextToken.secondary)
      .backgroundColor(this.group === idx ? 'rgba(255,255,255,0.12)' : 'rgba(0,0,0,0)')
      .border({
        width: this.group === idx ? 1 : 0,
        color: this.group === idx ? 'rgba(255,255,255,0.16)' : 'rgba(0,0,0,0)',
        radius: Radius.full
      })
      .borderRadius(Radius.full)
      .height(40)
      .width('100%')
      .onClick(() => {
        this.group = idx;
        this.contentScroller.scrollTo({ xOffset: 0, yOffset: 0 });
      })
  }

  build() {
    Stack() {
      Column()
        .width('100%')
        .height('100%')
        .radialGradient({
          center: ['20%', '0%'],
          radius: '90%',
          colors: [['rgba(56,189,248,0.08)', 0.0], ['rgba(8,12,20,0.0)', 1.0]]
        })

      Column() {
        // ---- Unified frosted header bar ----
        Row({ space: Space.s3 }) {
          Button('← 返回')
            .fontSize(Font.label)
            .padding({ left: 14, right: 14 })
            .fontColor(TextToken.secondary)
            .backgroundColor(Control.pillBg)
            .border({ width: 1, color: Control.pillBorder, radius: Radius.full })
            .borderRadius(Radius.full)
            .height(34)
            .onClick(() => {
              router.back();
            })
          Text('设置')
            .fontSize(Font.title)
            .fontWeight(FontWeight.Bold)
            .fontColor(TextToken.primary)
          Blank()
        }
        .width('100%')
        .height(Size.topBar)
        .padding({ left: Space.s6, right: Space.s6 })
        .backgroundColor(Surface.glassBar)
        .backgroundBlurStyle(BlurStyle.Thin, { colorMode: ThemeColorMode.DARK })
        .border({ width: { bottom: 1 }, color: Surface.hairlineSoft })

        Row() {
          if (this.landscape) {
            Column({ space: Space.s2 }) {
              this.railTab(0, '控制与显示')
              this.railTab(1, '存储与存档')
              this.railTab(2, '联机与上报')
              this.railTab(3, '关于与版本')
            }
            .width(196)
            .height('100%')
            .padding({ left: Space.s5, right: Space.s3, top: Space.s4 })
            .border({ width: { right: 1 }, color: Surface.hairlineSoft })
          }

          Scroll(this.contentScroller) {
            Column({ space: Space.s2 }) {
              if (!this.landscape || this.group === 0) {
                // ---- 控制 ----
                this.heading('控制')

          Row() {
            Column({ space: Space.s1 }) {
              Text('按键布局')
                .fontSize(Font.label)
                .fontColor(TextToken.primary)
                .width('100%')
                .textAlign(TextAlign.Start)
              Text('拖动调整虚拟按键的位置与大小')
                .fontSize(Font.caption)
                .fontColor(TextToken.tertiary)
                .width('100%')
                .textAlign(TextAlign.Start)
            }
            .layoutWeight(1)
            .alignItems(HorizontalAlign.Start)
            Button('调整 →')
              .fontSize(Font.caption)
              .fontWeight(FontWeight.Bold)
              .fontColor('#05070B')
              .backgroundColor('#F8FAFC')
              .borderRadius(Radius.full)
              .height(34)
              .padding({ left: Space.s4, right: Space.s4 })
              .onClick(() => this.openPadEditor())
          }
          .width('100%')
          .padding({ top: Space.s2, bottom: Space.s2 })

          this.stepRow('按键不透明度', `${Math.round(this.padOpacity * 100)}%`,
            () => {
              this.padOpacity = Math.max(0.2, Math.round((this.padOpacity - 0.1) * 10) / 10);
              this.savePref(PREF_OPACITY, this.padOpacity);
            },
            () => {
              this.padOpacity = Math.min(1.0, Math.round((this.padOpacity + 0.1) * 10) / 10);
              this.savePref(PREF_OPACITY, this.padOpacity);
            })

          this.stepRow('按键大小', `${this.padScale.toFixed(2)}×`,
            () => {
              this.padScale = Math.max(0.6, Math.round((this.padScale - 0.05) * 100) / 100);
              this.savePref(PREF_SCALE, this.padScale);
            },
            () => {
              this.padScale = Math.min(1.6, Math.round((this.padScale + 0.05) * 100) / 100);
              this.savePref(PREF_SCALE, this.padScale);
            })

          // ---- 声音与性能 HUD ----
          this.heading('声音与显示')

          this.stepRow('游戏主音量', this.audioMuted ? '已静音' : `${this.audioVolume}%`,
            () => {
              this.audioVolume = Math.max(0, this.audioVolume - 10);
              this.audioMuted = this.audioVolume === 0;
              this.saveLibraryAudio();
            },
            () => {
              this.audioVolume = Math.min(100, this.audioVolume + 10);
              this.audioMuted = false;
              this.saveLibraryAudio();
            })

          Row() {
            Text('静音模式')
              .fontSize(Font.label)
              .fontColor(TextToken.secondary)
              .layoutWeight(1)
            Toggle({ type: ToggleType.Switch, isOn: this.audioMuted })
              .selectedColor(Semantic.coral)
              .onChange((isOn: boolean) => {
                this.audioMuted = isOn;
                this.saveLibraryAudio();
              })
          }
          .width('100%')
          .padding({ top: Space.s2, bottom: Space.s2 })

          Row() {
            Text('默认显示帧率浮窗')
              .fontSize(Font.label)
              .fontColor(TextToken.secondary)
              .layoutWeight(1)
            Toggle({ type: ToggleType.Switch, isOn: this.fpsDefaultVisible })
              .selectedColor(Semantic.success)
              .onChange((isOn: boolean) => this.saveHudDefault(isOn))
          }
          .width('100%')
          .padding({ top: Space.s2, bottom: Space.s2 })

          Column({ space: Space.s2 }) {
            Row() {
              Text('画面比例')
                .fontSize(Font.label)
                .fontColor(TextToken.secondary)
                .layoutWeight(1)
              Text(this.aspectMode === 'stretch' ? '铺满全屏' : this.aspectMode)
                .fontSize(Font.caption)
                .fontColor(TextToken.secondary)
            }
            .width('100%')
            Row({ space: Space.s2 }) {
              Button('铺满全屏')
                .layoutWeight(1).height(34).fontSize(Font.caption)
                .fontWeight(this.aspectMode === 'stretch' ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.aspectMode === 'stretch' ? '#05070B' : TextToken.secondary)
                .backgroundColor(this.aspectMode === 'stretch' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full)
                .onClick(() => this.saveAspectMode('stretch'))
              Button('16:9')
                .layoutWeight(1).height(34).fontSize(Font.caption)
                .fontWeight(this.aspectMode === '16:9' ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.aspectMode === '16:9' ? '#05070B' : TextToken.secondary)
                .backgroundColor(this.aspectMode === '16:9' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full)
                .onClick(() => this.saveAspectMode('16:9'))
              Button('4:3')
                .layoutWeight(1).height(34).fontSize(Font.caption)
                .fontWeight(this.aspectMode === '4:3' ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.aspectMode === '4:3' ? '#05070B' : TextToken.secondary)
                .backgroundColor(this.aspectMode === '4:3' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full)
                .onClick(() => this.saveAspectMode('4:3'))
              Button('21:9')
                .layoutWeight(1).height(34).fontSize(Font.caption)
                .fontWeight(this.aspectMode === '21:9' ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.aspectMode === '21:9' ? '#05070B' : TextToken.secondary)
                .backgroundColor(this.aspectMode === '21:9' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full)
                .onClick(() => this.saveAspectMode('21:9'))
            }
            .width('100%')
          }
          .width('100%')
          .padding({ top: Space.s2, bottom: Space.s2 })

          Column({ space: Space.s2 }) {
            Row() {
              Text('运行模式（重进游戏生效）')
                .fontSize(Font.label)
                .fontColor(TextToken.secondary)
                .layoutWeight(1)
              Text(this.opMode === 'handheld' ? '掌机 720p（省电提帧）' : this.opMode === 'docked' ? '主机 900p+' : '默认配置（推荐）')
                .fontSize(Font.caption)
                .fontColor(TextToken.secondary)
            }
            .width('100%')
            Row({ space: Space.s2 }) {
              Button('掌机 720p')
                .layoutWeight(1).height(34).fontSize(Font.caption)
                .fontWeight(this.opMode === 'handheld' ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.opMode === 'handheld' ? '#05070B' : TextToken.secondary)
                .backgroundColor(this.opMode === 'handheld' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full)
                .onClick(() => this.saveOpMode('handheld'))
              Button('主机 900p+')
                .layoutWeight(1).height(34).fontSize(Font.caption)
                .fontWeight(this.opMode === 'docked' ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.opMode === 'docked' ? '#05070B' : TextToken.secondary)
                .backgroundColor(this.opMode === 'docked' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full)
                .onClick(() => this.saveOpMode('docked'))
              Button('默认配置')
                .layoutWeight(1).height(34).fontSize(Font.caption)
                .fontWeight(this.opMode === 'auto' ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.opMode === 'auto' ? '#05070B' : TextToken.secondary)
                .backgroundColor(this.opMode === 'auto' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full)
                .onClick(() => this.saveOpMode('auto'))
            }
            .width('100%')
          }
          .width('100%')
          .padding({ top: Space.s2, bottom: Space.s2 })

          // ---- 系统语言: DM_LANG in every installed game's env.txt ----
          Column({ space: Space.s2 }) {
            Row() {
              Text('系统语言')
                .fontSize(Font.label)
                .fontColor(TextToken.secondary)
                .layoutWeight(1)
              Text(sysLangLabel(this.sysLang))
                .fontSize(Font.caption)
                .fontColor(TextToken.secondary)
            }
            .width('100%')
            // Wraps: eight chips do not fit in one row on a narrow (portrait) screen.
            Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start }) {
              ForEach(SYS_LANG_OPTIONS, (opt: SysLangOption) => {
                Button(opt.label)
                  .height(34)
                  .fontSize(Font.caption)
                  .fontWeight(this.sysLang === opt.value ? FontWeight.Bold : FontWeight.Regular)
                  .fontColor(this.sysLang === opt.value ? '#05070B' : TextToken.secondary)
                  .backgroundColor(this.sysLang === opt.value ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                  .borderRadius(Radius.full)
                  .padding({ left: Space.s4, right: Space.s4 })
                  .margin({ right: Space.s2, bottom: Space.s2 })
                  .onClick(() => { this.saveSysLang(opt.value); })
              }, (opt: SysLangOption) => opt.value)
            }
            .width('100%')
            Text('切换后立即写入所有已装游戏的 env.txt（DM_LANG），重进游戏生效；游戏缺少该语言文本时会自动回退英文。')
              .fontSize(Font.caption)
              .fontColor(TextToken.tertiary)
              .width('100%')
              .textAlign(TextAlign.Start)
          }
          .width('100%')
          .padding({ top: Space.s2, bottom: Space.s2 })

          Row() {
            Column({ space: 2 }) {
              Text('手柄管理').fontSize(Font.label).fontColor(TextToken.primary)
              Text(this.connectedPadCount > 0
                ? `已连接 ${this.connectedPadCount} 个手柄 · ${this.padFaceLayout === 'xbox' ? 'Xbox 互换布局' : '任天堂标准布局'}`
                : `未连接外接手柄 · 槽位分配 / 布局切换 / 改键 / 测试`)
                .fontSize(Font.caption)
                .fontColor(this.connectedPadCount > 0 ? Semantic.success : TextToken.tertiary)
            }.layoutWeight(1).alignItems(HorizontalAlign.Start)
            Button('管理 →')
              .fontSize(Font.caption)
              .fontWeight(FontWeight.Bold)
              .fontColor('#05070B')
              .backgroundColor('#F8FAFC')
              .borderRadius(Radius.full)
              .height(34)
              .padding({ left: Space.s4, right: Space.s4 })
              .onClick(() => {
                router.pushUrl({ url: 'pages/ControllerPage' }).catch(() => {
                  this.showToast('无法打开手柄管理页面');
                });
              })
          }
          .width('100%')
          .padding({ top: Space.s2, bottom: Space.s2 })
              }

              if (!this.landscape || this.group === 1) {
                // ---- 数据 ----
                this.heading('数据')
          // Written inline rather than through a @Builder: a builder's parameters are captured when it is called,
          // so the row kept showing 计算中… after gamesBytes arrived (measured: the log said 15808253577 while the
          // label never changed).
          Row() {
            Text('游戏数据')
              .fontSize(Font.label)
              .fontColor(TextToken.secondary)
              .width(120)
              .textAlign(TextAlign.Start)
            Text(this.gamesMeasuring ? '计算中…' : humanSize(this.gamesBytes))
              .fontSize(Font.label)
              .fontColor(this.gamesMeasuring || this.gamesBytes < 0 ? TextToken.tertiary : TextToken.primary)
              .layoutWeight(1)
              .textAlign(TextAlign.End)
          }
          .width('100%')
          .padding({ top: Space.s2, bottom: Space.s2 })

          Row() {
            Text('缓存')
              .fontSize(Font.label)
              .fontColor(TextToken.secondary)
              .width(120)
              .textAlign(TextAlign.Start)
            Text(this.cacheBytes < 0 ? '计算中…' : humanSize(this.cacheBytes))
              .fontSize(Font.label)
              .fontColor(this.cacheBytes < 0 ? TextToken.tertiary : TextToken.primary)
              .layoutWeight(1)
              .textAlign(TextAlign.End)
          }
          .width('100%')
          .padding({ top: Space.s2, bottom: Space.s2 })

          Row() {
            Blank()
            Button(this.busy ? '清理中…' : '清理缓存')
              .fontSize(Font.label - 1)
              .fontColor(this.cacheBytes > 0 ? '#FFE4E6' : TextToken.tertiary)
              .backgroundColor(this.cacheBytes > 0 ? 'rgba(244,63,94,0.20)' : 'rgba(255,255,255,0.05)')
              .border({
                width: 1,
                color: this.cacheBytes > 0 ? 'rgba(251,113,133,0.40)' : 'rgba(255,255,255,0.10)',
                radius: Radius.full
              })
              .borderRadius(Radius.full)
              .height(36)
              .padding({ left: Space.s5, right: Space.s5 })
              .enabled(this.cacheBytes > 0 && !this.busy)
              .onClick(() => { this.confirmClear = true; })
          }
          .width('100%')
          .padding({ top: Space.s2, bottom: Space.s2 })

          // ---- 存档 (P2.3) ----
          // One row per game that has a save, with the restore action only where an import left a backup - the
          // list is how a player finds their way back after a bad import without hunting through files.
          this.heading('存档')
          if (!this.savesLoaded) {
            Text('读取中…')
              .fontSize(Font.label)
              .fontColor(TextToken.tertiary)
              .width('100%')
              .textAlign(TextAlign.Start)
              .padding({ top: Space.s2, bottom: Space.s2 })
          } else if (this.saves.length === 0) {
            Text('还没有存档。进入游戏并保存一次后，这里会列出来。')
              .fontSize(Font.label)
              .fontColor(TextToken.tertiary)
              .width('100%')
              .textAlign(TextAlign.Start)
              .padding({ top: Space.s2, bottom: Space.s2 })
          } else {
            ForEach(this.saves, (s: SaveEntry) => {
              Row({ space: Space.s3 }) {
                Column({ space: 2 }) {
                  Text(s.name)
                    .fontSize(Font.label)
                    .fontColor(TextToken.primary)
                    .maxLines(1)
                    .textOverflow({ overflow: TextOverflow.Ellipsis })
                    .width('100%')
                    .textAlign(TextAlign.Start)
                  Text(`${humanSize(s.bytes)} · ${s.files} 个文件${s.hasBackup ? ' · 有备份' : ''}`)
                    .fontSize(Font.caption)
                    .fontColor(TextToken.tertiary)
                    .width('100%')
                    .textAlign(TextAlign.Start)
                }
                .layoutWeight(1)
                .alignItems(HorizontalAlign.Start)
                if (s.hasBackup) {
                  Button('恢复备份')
                    .fontSize(Font.caption)
                    .fontColor(TextToken.primary)
                    .backgroundColor('rgba(255,255,255,0.07)')
                    .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
                    .borderRadius(Radius.full)
                    .height(32)
                    .padding({ left: Space.s3, right: Space.s3 })
                    .onClick(() => { this.pendingRestore = s.titleId; })
                }
              }
              .width('100%')
              .padding({ top: Space.s2, bottom: Space.s2 })
            }, (s: SaveEntry) => s.titleId)
          }
              }

              if (!this.landscape || this.group === 2) {
                // ---- 游戏库来源 (P3.3) ----
                // A pack server on the same network publishes what it holds at /list; the library reads that list and
                // streams a container down. Empty = only the packs already imported.
                this.heading('游戏库来源')
          Column({ space: Space.s2 }) {
            Text('填入电脑上 pack_server 的地址，游戏库会列出它上面的游戏包，可以直接下载。')
              .fontSize(Font.caption).fontColor(TextToken.secondary).width('100%')
            Row({ space: Space.s2 }) {
              TextInput({ text: this.sourceText, placeholder: '192.168.1.10:28899' })
                .fontSize(Font.label)
                .fontColor(TextToken.primary)
                .placeholderColor(TextToken.tertiary)
                .backgroundColor('rgba(255,255,255,0.06)')
                .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
                .borderRadius(Radius.full)
                .height(38)
                .padding({ left: Space.s4, right: Space.s4 })
                .layoutWeight(1)
                .type(InputType.Normal)
                .onChange((v: string) => { this.sourceText = v; })
              Button('保存')
                .fontSize(Font.caption)
                .fontWeight(FontWeight.Bold)
                .fontColor('#05070B')
                .backgroundColor('#F8FAFC')
                .borderRadius(Radius.full)
                .height(38)
                .padding({ left: Space.s5, right: Space.s5 })
                .onClick(() => this.saveSource())
            }.width('100%')
            if (this.sourceSaved.length > 0) {
              Text('已保存：' + this.sourceSaved)
                .fontSize(Font.caption).fontColor(TextToken.secondary).width('100%')
            }
          }.width('100%').padding({ top: Space.s2, bottom: Space.s3 })

          // ---- 诊断与反馈中心 (P1/P2) ----
          this.heading('诊断与反馈')
          Column({ space: Space.s2 }) {
            Text('可选诊断上传中继（留空则仅本地保存或上传至上方局域网 pack_server；绝不自动后台上传）。')
              .fontSize(Font.caption).fontColor(TextToken.secondary).width('100%')
            Row({ space: Space.s2 }) {
              TextInput({ text: this.relayText, placeholder: DEFAULT_DIAG_RELAY })
                .fontSize(Font.label)
                .fontColor(TextToken.primary)
                .placeholderColor(TextToken.tertiary)
                .backgroundColor('rgba(255,255,255,0.06)')
                .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
                .borderRadius(Radius.full)
                .height(38)
                .padding({ left: Space.s4, right: Space.s4 })
                .layoutWeight(1)
                .type(InputType.Normal)
                .onChange((v: string) => { this.relayText = v; })
              Button('保存')
                .fontSize(Font.caption)
                .fontWeight(FontWeight.Bold)
                .fontColor('#05070B')
                .backgroundColor('#F8FAFC')
                .borderRadius(Radius.full)
                .height(38)
                .padding({ left: Space.s5, right: Space.s5 })
                .onClick(() => this.saveRelay())
            }.width('100%')
            if (this.relaySaved.length > 0) {
              Text('已配置中继：' + this.relaySaved)
                .fontSize(Font.caption).fontColor(TextToken.secondary).width('100%')
            }

            Row({ space: Space.s2 }) {
              Button('查看最近日志')
                .fontSize(Font.caption)
                .fontColor(TextToken.primary)
                .backgroundColor('rgba(255,255,255,0.07)')
                .border({ width: 1, color: 'rgba(255,255,255,0.13)', radius: Radius.full })
                .borderRadius(Radius.full)
                .height(34)
                .padding({ left: Space.s4, right: Space.s4 })
                .onClick(() => this.refreshDiagLogs(false))
              Button('仅看 [RED]')
                .fontSize(Font.caption)
                .fontColor('#FCD34D')
                .backgroundColor('rgba(245,158,11,0.10)')
                .border({ width: 1, color: 'rgba(245,158,11,0.32)', radius: Radius.full })
                .borderRadius(Radius.full)
                .height(34)
                .padding({ left: Space.s4, right: Space.s4 })
                .onClick(() => this.refreshDiagLogs(true))
              Button('存档自检')
                .fontSize(Font.caption)
                .fontColor(TextToken.secondary)
                .backgroundColor('rgba(255,255,255,0.06)')
                .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
                .borderRadius(Radius.full)
                .height(34)
                .padding({ left: Space.s4, right: Space.s4 })
                .onClick(() => this.runSaveTestNow())
            }.width('100%').padding({ top: Space.s1 })

            if (this.diagLogs.length > 0) {
              Column({ space: 2 }) {
                ForEach(this.diagLogs, (l: string) => {
                  Text(l)
                    .fontSize(11)
                    .fontColor(l.indexOf('[RED]') >= 0 ? Semantic.warning : TextToken.tertiary)
                    .width('100%')
                    .textAlign(TextAlign.Start)
                }, (l: string, i: number) => 'dl' + i)
              }
              .width('100%')
              .padding(Space.s2)
              .backgroundColor(Bg.card)
              .borderRadius(Radius.md)
            }

            if (this.localReports.length > 0) {
              Text(`本地诊断报告 (${this.localReports.length})`)
                .fontSize(Font.label)
                .fontColor(TextToken.secondary)
                .width('100%')
                .padding({ top: Space.s2 })
              ForEach(this.localReports.slice(0, 6), (rep: LocalReportEntry) => {
                Row({ space: Space.s2 }) {
                  Column({ space: 2 }) {
                    Text(`${rep.gameName}${rep.category.length > 0 ? ' · ' + rep.category : ''}`)
                      .fontSize(Font.caption)
                      .fontColor(TextToken.primary)
                      .maxLines(1)
                      .textOverflow({ overflow: TextOverflow.Ellipsis })
                    Text(`${new Date(rep.whenMs).toISOString().replace('T', ' ').substring(0, 16)}${rep.bytes > 0 ? ' · ' + humanSize(rep.bytes) : ''}`)
                      .fontSize(11)
                      .fontColor(TextToken.tertiary)
                  }.layoutWeight(1).alignItems(HorizontalAlign.Start)

                  Button('导出')
                    .fontSize(Font.caption)
                    .fontColor(TextToken.primary)
                    .backgroundColor('rgba(255,255,255,0.08)')
                    .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
                    .borderRadius(Radius.full)
                    .height(30)
                    .padding({ left: 12, right: 12 })
                    .onClick(() => { this.exportLocalReport(rep); })
                }.width('100%').padding({ top: 4, bottom: 4 })
              }, (rep: LocalReportEntry) => rep.titleId + '_' + rep.id)
            }
          }.width('100%').padding({ top: Space.s2, bottom: Space.s3 })
              }

              if (!this.landscape || this.group === 3) {
                // ---- 关于 ----
                this.heading('关于')
          Row() {
            Text('版本').fontSize(Font.label).fontColor(TextToken.secondary).width(120).textAlign(TextAlign.Start)
            Text(`${this.buildInfo.versionName} (${this.buildInfo.versionCode}) · ${this.buildInfo.gitSha}`)
              .fontSize(Font.label).fontColor(TextToken.primary).layoutWeight(1).textAlign(TextAlign.End)
          }.width('100%').padding({ top: Space.s2, bottom: Space.s2 })
            .onClick(() => this.onVersionTap())

          Row({ space: Space.s2 }) {
            Column({ space: 2 }) {
              Text('应用更新').fontSize(Font.label).fontColor(TextToken.secondary)
              Text(this.updateStatusText.length > 0 ? this.updateStatusText : `当前版本 v${this.buildInfo.versionName}`)
                .fontSize(Font.caption)
                .fontColor(this.updateRelease !== null ? Semantic.accentHover : TextToken.tertiary)
            }.layoutWeight(1).alignItems(HorizontalAlign.Start)

            Button(this.updateChecking ? '检查中…' : (this.updateRelease !== null ? '查看新版本' : '检查更新'))
              .fontSize(Font.caption)
              .fontWeight(FontWeight.Medium)
              .fontColor(this.updateRelease !== null ? '#05070B' : TextToken.primary)
              .backgroundColor(this.updateRelease !== null ? '#F8FAFC' : 'rgba(255,255,255,0.08)')
              .border({ width: 1, color: this.updateRelease !== null ? '#FFFFFF' : 'rgba(255,255,255,0.16)', radius: Radius.full })
              .borderRadius(Radius.full)
              .height(34)
              .padding({ left: Space.s4, right: Space.s4 })
              .enabled(!this.updateChecking)
              .onClick(() => {
                if (this.updateRelease !== null) {
                  this.updateModalOpen = true;
                } else {
                  this.checkUpdateNow();
                }
              })
          }.width('100%').padding({ top: Space.s2, bottom: Space.s2 })
          Row() {
            Text('设备').fontSize(Font.label).fontColor(TextToken.secondary).width(120).textAlign(TextAlign.Start)
            Text(`${this.buildInfo.deviceModel} · ${this.buildInfo.arch}`)
              .fontSize(Font.label).fontColor(TextToken.tertiary).layoutWeight(1).textAlign(TextAlign.End)
          }.width('100%').padding({ top: Space.s2, bottom: Space.s2 })
          // The self test's lines, shown only after it has run.
          // The controller probe's answer.
          if (this.padLines.length > 0) {
            Column({ space: 2 }) {
              ForEach(this.padLines, (l: string) => {
                Text(l)
                  .fontSize(Font.caption)
                  .fontColor(l.indexOf('手柄') >= 0 ? Semantic.success : TextToken.tertiary)
                  .width('100%')
                  .textAlign(TextAlign.Start)
              }, (l: string, i: number) => 'p' + i)
            }
            .width('100%')
            .padding({ left: Space.s2, right: Space.s2, top: Space.s2, bottom: Space.s2 })
          }
          if (this.selfTestLines.length > 0) {
            Column({ space: 2 }) {
              ForEach(this.selfTestLines, (l: string) => {
                Text(l)
                  .fontSize(Font.caption)
                  .fontColor(l.startsWith('FAIL') ? Semantic.warning : TextToken.tertiary)
                  .width('100%')
                  .textAlign(TextAlign.Start)
              }, (l: string, i: number) => `${i}`)
            }
            .width('100%')
            .padding({ left: Space.s2, right: Space.s2, top: Space.s2, bottom: Space.s2 })
          }
          Row() {
            Text('日志').fontSize(Font.label).fontColor(TextToken.secondary).width(120).textAlign(TextAlign.Start)
            Text('游戏目录下的 host.log / crash.txt').fontSize(Font.label).fontColor(TextToken.primary).layoutWeight(1).textAlign(TextAlign.End)
          }.width('100%').padding({ top: Space.s2, bottom: Space.s2 })
          Row({ space: Space.s3 }) {
            Blank()
            Button(`更新日志 (v${this.buildInfo.versionName})`)
              .fontSize(Font.caption + 1)
              .fontColor(TextToken.primary)
              .backgroundColor('rgba(255,255,255,0.08)')
              .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
              .borderRadius(Radius.full)
              .height(36)
              .padding({ left: Space.s5, right: Space.s5 })
              .onClick(() => {
                this.openChangelog(false);
              })
            Button('复制设备与构建信息')
              .fontSize(Font.caption + 1)
              .fontColor(TextToken.secondary)
              .backgroundColor('rgba(255,255,255,0.05)')
              .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
              .borderRadius(Radius.full)
              .height(36)
              .padding({ left: Space.s5, right: Space.s5 })
              .onClick(() => { this.copyBuildSummary(); })
          }
          .width('100%')
          .padding({ top: Space.s2 })

          Blank().height(Space.s6)
              }
            }
            .width('100%')
            .constraintSize({ maxWidth: 680 })
            .padding({ left: Space.s6, right: Space.s6 })
            .alignItems(HorizontalAlign.Start)
          }
          .layoutWeight(1)
          .height('100%')
          .scrollBar(BarState.Auto)
          .align(Alignment.TopStart)
        }
        .width('100%')
        .layoutWeight(1)
      }
      .width('100%')
      .height('100%')

      if (this.changelogOpen) {
        Stack({ alignContent: Alignment.Center }) {
          Column()
            .width('100%')
            .height('100%')
            .backgroundColor('rgba(0,0,0,0.72)')
            .onClick(() => { this.changelogOpen = false; })
          Column({ space: Space.s3 }) {
            Row({ space: Space.s2 }) {
              Text('版本更新日志')
                .fontSize(Font.title)
                .fontWeight(FontWeight.Bold)
                .fontColor('#FFFFFF')
              Blank()
              Button(this.changelogLoading ? '拉取中…' : '刷新')
                .fontSize(Font.caption)
                .fontColor(TextToken.secondary)
                .backgroundColor('rgba(255,255,255,0.08)')
                .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
                .borderRadius(Radius.full)
                .height(34)
                .padding({ left: Space.s3, right: Space.s3 })
                .enabled(!this.changelogLoading)
                .onClick(() => { this.openChangelog(true); })
              Button('✕')
                .fontSize(Font.label)
                .fontColor(TextToken.secondary)
                .backgroundColor('rgba(255,255,255,0.08)')
                .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
                .borderRadius(Radius.full)
                .width(34)
                .height(34)
                .padding(0)
                .onClick(() => { this.changelogOpen = false; })
            }
            .width('100%')
            if (this.changelogLoading && this.changelog.length === 0) {
              Column({ space: Space.s2 }) {
                Text(`正在从 GitHub Release 拉取 v${this.buildInfo.versionName} 更新日志…`)
                  .fontSize(Font.label)
                  .fontColor(TextToken.secondary)
              }
              .width('100%')
              .layoutWeight(1)
              .justifyContent(FlexAlign.Center)
            } else if (this.changelog.length === 0) {
              Column({ space: Space.s3 }) {
                Text(this.changelogError.length > 0 ? this.changelogError : '暂无更新日志')
                  .fontSize(Font.label)
                  .fontColor(TextToken.secondary)
                Row({ space: Space.s2 }) {
                  Button('重试')
                    .fontSize(Font.caption)
                    .fontColor('#05070B')
                    .backgroundColor('#F8FAFC')
                    .borderRadius(Radius.full)
                    .height(34)
                    .padding({ left: Space.s4, right: Space.s4 })
                    .onClick(() => { this.openChangelog(true); })
                  Button('浏览器查看')
                    .fontSize(Font.caption)
                    .fontColor(TextToken.primary)
                    .backgroundColor('rgba(255,255,255,0.08)')
                    .borderRadius(Radius.full)
                    .height(34)
                    .padding({ left: Space.s4, right: Space.s4 })
                    .onClick(() => {
                      const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext | undefined;
                      openUpdateLink(ctx, RELEASES_PAGE_URL).then((msg: string) => this.showToast(msg));
                    })
                }
              }
              .width('100%')
              .layoutWeight(1)
              .justifyContent(FlexAlign.Center)
            } else {
              if (this.changelogError.length > 0) {
                Text(`${this.changelogError}（当前显示离线缓存）`)
                  .fontSize(Font.caption)
                  .fontColor(TextToken.tertiary)
                  .width('100%')
              }
              Scroll() {
                Column({ space: Space.s3 }) {
                  ForEach(this.changelog, (rel: ChangelogRelease) => {
                    Column({ space: Space.s2 }) {
                      Row({ space: Space.s2 }) {
                        Text(this.changelogExpanded === rel.version ? '▾' : '▸')
                          .fontSize(Font.label)
                          .fontColor(TextToken.secondary)
                        Text(rel.version)
                          .fontSize(Font.body)
                          .fontWeight(FontWeight.Bold)
                          .fontColor('#FFFFFF')
                        if (normalizeVersion(rel.version) === normalizeVersion(this.buildInfo.versionName)) {
                          Text('当前版本')
                            .fontSize(Font.caption)
                            .fontColor('#05070B')
                            .padding({ left: 6, right: 6, top: 2, bottom: 2 })
                            .backgroundColor('#F8FAFC')
                            .borderRadius(Radius.full)
                        }
                        Blank()
                        Text(rel.date)
                          .fontSize(Font.caption)
                          .fontColor(TextToken.tertiary)
                          .padding({ left: 8, right: 8, top: 2, bottom: 2 })
                          .backgroundColor('rgba(255,255,255,0.06)')
                          .borderRadius(Radius.full)
                      }
                      .width('100%')
                      .onClick(() => {
                        this.changelogExpanded = this.changelogExpanded === rel.version ? '' : rel.version;
                      })
                      if (this.changelogExpanded === rel.version) {
                        ForEach(rel.sections, (sec: ChangelogSection) => {
                          Column({ space: 4 }) {
                            Text(sec.title)
                              .fontSize(Font.label)
                              .fontWeight(FontWeight.Medium)
                              .fontColor(TextToken.secondary)
                            ForEach(sec.items, (item: string) => {
                              Text(`• ${item}`)
                                .fontSize(Font.caption)
                                .fontColor('rgba(226,232,240,0.92)')
                                .lineHeight(18)
                                .width('100%')
                                .textAlign(TextAlign.Start)
                            }, (item: string, idx: number) => `${rel.version}_${sec.key}_${idx}`)
                          }
                          .width('100%')
                          .alignItems(HorizontalAlign.Start)
                        }, (sec: ChangelogSection) => `${rel.version}_${sec.key}`)
                      }
                    }
                    .width('100%')
                    .padding(Space.s4)
                    .backgroundColor('rgba(255,255,255,0.04)')
                    .border({ width: 1, color: 'rgba(255,255,255,0.09)', radius: 16 })
                    .borderRadius(16)
                  }, (rel: ChangelogRelease) => rel.version)
                }
                .width('100%')
              }
              .layoutWeight(1)
              .scrollBar(BarState.Auto)
            }
          }
          .width('86%')
          .height('80%')
          .constraintSize({ maxWidth: 680 })
          .padding(Space.s5)
          .linearGradient({
            angle: 160,
            colors: [['rgba(26,32,46,0.94)', 0.0], ['rgba(11,14,22,0.96)', 1.0]]
          })
          .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
          .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: 26 })
          .borderRadius(26)
          .shadow({ radius: 56, color: 'rgba(0,0,0,0.72)', offsetX: 0, offsetY: 18 })
        }
        .width('100%')
        .height('100%')
        .zIndex(Z.modal)
      }

      if (this.updateModalOpen && this.updateRelease !== null) {
        UpdateModal({
          currentVersion: this.buildInfo.versionName,
          release: this.updateRelease,
          onDownload: () => {
            const rel: UpdateRelease | null = this.updateRelease;
            this.updateModalOpen = false;
            if (rel !== null) {
              const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
              openUpdateLink(ctx, rel.downloadUrl).then((msg: string) => {
                this.showToast(msg);
              });
            }
          },
          onCopyLink: () => {
            const rel: UpdateRelease | null = this.updateRelease;
            if (rel !== null) {
              copyToClipboard(rel.downloadUrl).then((ok: boolean) => {
                this.showToast(ok ? '已复制下载链接' : '复制失败');
              });
            }
          },
          onIgnore: () => {
            const rel: UpdateRelease | null = this.updateRelease;
            this.updateModalOpen = false;
            this.updateRelease = null;
            this.updateStatusText = '已忽略该版本更新';
            if (rel !== null) {
              const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
              dismissUpdateVersion(ctx, rel.version).then(() => {});
              this.showToast(`已忽略 v${rel.version}`);
            }
          },
          onClose: () => { this.updateModalOpen = false; }
        })
      }

      if (this.toast.length > 0) {
        Text(this.toast)
          .fontSize(Font.label)
          .fontColor(TextToken.primary)
          .backgroundColor(Surface.glassDark)
          .border({ width: 1, color: Surface.hairlineTop, radius: Radius.full })
          .borderRadius(Radius.full)
          .padding({ left: Space.s4, right: Space.s4, top: Space.s2, bottom: Space.s2 })
          .position({ bottom: Space.s5, left: '50%' })
          .translate({ x: '-50%' })
          .zIndex(Z.toast)
      }

      ConfirmDialog({
        visible: this.confirmClear,
        title: '清理缓存？',
        body: this.cacheBytes > 0
          ? `将删除 ${humanSize(this.cacheBytes)} 临时文件（未完成的导入会丢失进度）。游戏数据和存档不受影响。`
          : '没有可清理的缓存。',
        confirmLabel: '清理',
        cancelLabel: '取消',
        destructive: true,
        onConfirm: () => this.doClear(),
        onCancel: () => { this.confirmClear = false; }
      })

      // Restoring a backup replaces the live save, so it asks first like every other destructive action.
      ConfirmDialog({
        visible: this.pendingRestore.length > 0,
        title: '恢复备份？',
        body: '将用上次导入前的备份替换当前存档。当前存档会被备份覆盖，但游戏数据不受影响。',
        confirmLabel: '恢复',
        cancelLabel: '取消',
        destructive: true,
        onConfirm: () => this.doRestore(),
        onCancel: () => { this.pendingRestore = ''; }
      })
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Bg.base)
    .onAreaChange((_o: Area, n: Area) => {
      const w: number = n.width as number;
      const h: number = n.height as number;
      if (w > 0 && h > 0) this.landscape = w > h;
    })
  }
}
