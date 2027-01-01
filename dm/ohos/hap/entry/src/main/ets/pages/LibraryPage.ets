/*
 * LibraryPage.ets - NXOHOS Obsidian Console Glass Game Library (Phase 2).
 *
 * Features dynamic blurred/hue ambient backdrop, frosted TopBar (游戏库 / 下载库 / 图库),
 * post-crash recovery banner (CrashRecoveryCard), Landscape Hero Focus Stage with direct
 * "启动游戏" + "详情" CTAs, compact 4-column vertical Grid (preserving scripts/nxctl.py
 * vertical swipe discovery), recent-launch-first order (the leftmost card is the last launched game,
 * focused by default on entry), and split-pane GameDetailSheet.
 */

import dmhost from 'libdmhost.so';
import { picker } from '@kit.CoreFileKit';
import { router } from '@kit.ArkUI';
import { preferences } from '@kit.ArkData';
import { common } from '@kit.AbilityKit';
import { Bg, Surface, Text as TextToken, Semantic, Platform, CoverPalette, Space, Font, Radius, Motion, Size, Z } from '../theme/Tokens';
import { GameEntry, gamesDir, listGames, deleteGameAsync, refreshMissingSizesAsync, humanSize, writeMeta, ImportStatus, verifyGame, gameVersion, VerifyResult, setKept, isStartable, displayName, readPackName, readPackNameZh, isSwitch2, imageUriFor } from './GameLibrary';
import { perfBadge, perfGrade } from './GamePerf';
import { readPackHeader, importPack, readStamp, writeStamp, PackInfo, ImportProgress } from './PackImport';
import { saveDir, backupDir, packSave, importSave, readSaveHeader, saveSize, hasBackup, SaveInfo, SaveProgress } from './SaveData';
import { KEY_LAST_EXITED_TITLE } from '../common/ExitFlow';
import { CrashInfo, detectUnackedCrash, ackCrash, getBuildInfo, copyToClipboard } from '../common/DiagReport';
import { UpdateRelease, checkForAppUpdate, dismissUpdateVersion, openUpdateLink } from '../common/AppUpdater';
import { UpdateModal } from '../components/UpdateBanner';
import { HeroSpotlight } from '../components/HeroSpotlight';
import { GameCard, CardState } from '../components/GameCard';
import { AddGameCard } from '../components/AddGameCard';
import { EmptyState } from '../components/EmptyState';
import { TopBar } from '../components/TopBar';
import { ImportBanner } from '../components/ImportBanner';
import { ImportPanel } from '../components/ImportPanel';
import { ConfirmDialog } from '../components/ConfirmDialog';
import { GameDetailSheet } from '../components/GameDetailSheet';
import { RemotePacksSection } from '../components/RemotePacksSection';
import { RemoteDownloads } from '../components/RemoteDownloads';
import { CrashRecoveryCard } from '../components/CrashRecoveryCard';
import { ReportSheet } from '../components/ReportSheet';
import { listCheatFiles, importCheatWithPicker } from '../common/CheatFiles';
import { OnboardingWizard } from '../components/OnboardingWizard';
import { badgesFor } from '../components/GameBadges';
import { applySysLangToGame, readSysLangSync } from '../common/SysLang';

interface Cell {
  isAdd: boolean;
  game: GameEntry | null;
}

@Entry
@Component
struct LibraryPage {
  @State activeTab: string = 'library';
  @State games: GameEntry[] = [];
  @State loading: boolean = true;
  @State focusIndex: number = 0;
  @State columns: number = 4;
  @State landscape: boolean = true;
  @State coverSize: number = Size.cardCoverLandscape;
  @State viewWidth: number = 0;
  @State viewHeight: number = 0;
  @State launchingTitle: string = '';
  @State toast: string = '';
  private toastTimer: number = -1;

  // ---- Import surface ----
  @State importPct: number = 0;
  @State importName: string = '';
  @State importDone: number = 0;
  @State importTotal: number = 0;
  @State importRemaining: string = '';
  @State importFile: string = '';
  @State showPanel: boolean = false;
  @State confirmKind: string = '';
  private pendingUri: string = '';
  private pendingInfo: PackInfo | null = null;
  private importTimer: number = -1;
  @State importCancelled: boolean = false;

  // ---- Remote download mirror ----
  @State remoteBusy: boolean = false;
  @State remotePct: number = 0;
  @State remoteName: string = '';
  private remoteTimer: number = -1;

  // ---- Detail sheet ----
  @State detailVisible: boolean = false;
  @State detailGame: GameEntry | null = null;
  @State detailVersion: string = '';
  @State detailVerifyNote: string = '';
  @State detailVerifyOk: boolean = true;
  @State detailVerifying: boolean = false;
  @State pendingDelete: string = '';
  @State deletingTitle: string = '';
  private measuringSizes: boolean = false;
  private sizeMeasureAttempted: Set<string> = new Set<string>();

  // ---- Saves ----
  @State saveBusy: boolean = false;
  @State saveNote: string = '';
  @State detailCheatCount: number = 0;
  private pendingSaveUri: string = '';
  private pendingSaveTitle: string = '';

  // ---- Post-crash recovery & ReportSheet ----
  @State lastCrash: CrashInfo | null = null;
  @State reportVisible: boolean = false;
  @State reportTitleId: string = '';
  @State reportGameName: string = '';
  @State onboardingVisible: boolean = false;
  // ---- In-app update prompt ----
  @State updateRelease: UpdateRelease | null = null;
  @State updateModalOpen: boolean = false;

  aboutToAppear(): void {
    this.reload(true);
    this.checkPendingCrash();
    this.checkOnboarding();
    this.checkAppUpdate();
    this.remoteTimer = setInterval(() => {
      const busy: boolean = RemoteDownloads.busy();
      const pct: number = RemoteDownloads.activePercent();
      const name: string = RemoteDownloads.activeName();
      if (busy !== this.remoteBusy) this.remoteBusy = busy;
      if (pct !== this.remotePct) this.remotePct = pct;
      if (name !== this.remoteName) this.remoteName = name;
    }, 500);
  }

  aboutToDisappear(): void {
    if (this.remoteTimer >= 0) { clearInterval(this.remoteTimer); this.remoteTimer = -1; }
  }

  onBackPress(): boolean {
    if (this.updateModalOpen) { this.updateModalOpen = false; return true; }
    if (this.onboardingVisible) { this.onboardingVisible = false; return true; }
    if (this.reportVisible) { this.reportVisible = false; return true; }
    if (this.confirmKind.length > 0) { this.onCancelConfirm(); return true; }
    if (this.detailVisible) { this.detailVisible = false; this.detailGame = null; return true; }
    if (this.showPanel) { this.showPanel = false; return true; }
    if (this.activeTab !== 'library') { this.activeTab = 'library'; return true; }
    return false;
  }

  private checkAppUpdate(): void {
    const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
    checkForAppUpdate(ctx, false).then((res) => {
      if (res.ok && res.hasUpdate && res.release !== null) {
        this.updateRelease = res.release;
      }
    }).catch(() => {});
  }

  private checkPendingCrash(): void {
    const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
    if (!ctx) return;
    detectUnackedCrash(ctx).then((c: CrashInfo | null) => {
      this.lastCrash = c;
    }).catch(() => {});
  }

  private checkOnboarding(): void {
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return;
    preferences.getPreferences(ctx, 'library').then((lib: preferences.Preferences) => {
      const done = lib.getSync('onboardingDone', false) as boolean;
      if (!done) {
        this.onboardingVisible = true;
      }
    }).catch(() => {});
  }

  private completeOnboarding(goDownloads: boolean): void {
    this.onboardingVisible = false;
    const ctx = this.getUIContext().getHostContext();
    if (ctx) {
      preferences.getPreferences(ctx, 'library').then((lib: preferences.Preferences) => {
        lib.putSync('onboardingDone', true);
        lib.flush();
      }).catch(() => {});
    }
    if (goDownloads) {
      this.activeTab = 'downloads';
    }
  }

  /**
   * Re-read the library. resetFocus is true when the page is entered: listGames() orders the games most recently
   * launched first, so focusing index 0 lands on the leftmost card — the game started last. Later reloads (delete,
   * lock, size fill-in, downloads, import) keep the current focus, clamped to the new list.
   */
  private reload(resetFocus: boolean = false): void {
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    const t0: number = Date.now();
    try {
      this.games = listGames(files);
    } catch (e) {
      const why: string = e instanceof Error ? e.message : JSON.stringify(e);
      console.error(`library: listing failed: ${why}`);
      this.showToast('读取游戏列表失败：' + why);
      this.games = [];
    }
    const ms: number = Date.now() - t0;
    console.info(`library: ${this.games.length} game(s) in ${ms} ms`);

    if (resetFocus) {
      this.focusIndex = 0;
      AppStorage.setOrCreate<string>(KEY_LAST_EXITED_TITLE, '');
    }
    if (this.games.length === 0) this.focusIndex = 0;
    else if (this.focusIndex >= this.games.length) this.focusIndex = this.games.length - 1;
    this.loading = false;
    this.kickSizeRefresh();
  }

  private kickSizeRefresh(): void {
    if (this.measuringSizes) return;
    const needs: boolean = this.games.some((g: GameEntry): boolean =>
      g.sizeBytes < 0 && g.titleId !== this.deletingTitle && !this.sizeMeasureAttempted.has(`${g.titleId}:${g.stamp}`));
    if (!needs) return;
    this.measuringSizes = true;
    const snapshot: GameEntry[] = this.games.slice();
    refreshMissingSizesAsync(snapshot, this.sizeMeasureAttempted, this.deletingTitle).then((updated: boolean) => {
      this.measuringSizes = false;
      if (updated) this.reload();
    }).catch(() => {
      this.measuringSizes = false;
    });
  }

  private relayout(w: number, h: number): void {
    if (w <= 0 || h <= 0) return;
    this.viewWidth = w;
    this.viewHeight = h;
    this.landscape = w > h;
    let cols: number;
    if (!this.landscape || w < 560) {
      cols = 2;
    } else if (w < 740) {
      cols = 3;
    } else if (w < 1080) {
      cols = 4;
    } else {
      cols = 5;
    }
    this.columns = cols;

    const side: number = Space.s6;
    const gap: number = 22;
    const usableW: number = w - side * 2;
    const fromWidth: number = (usableW - gap * (cols - 1)) / cols;
    // Landscape uses a jewel-like 62-74vp horizontal dock so Hero (152vp) achieves the exact 2.4x cinema ratio on 387vp phone screens
    const maxCover: number = this.landscape ? (h < 480 ? 62 : 78) : 112;
    this.coverSize = Math.floor(Math.max(58, Math.min(fromWidth, maxCover)));
  }

  private cells(): Cell[] {
    const out: Cell[] = [];
    for (const g of this.games) out.push({ isAdd: false, game: g });
    out.push({ isAdd: true, game: null });
    return out;
  }

  private focusedGame(): GameEntry | null {
    if (this.games.length === 0) return null;
    if (this.focusIndex >= 0 && this.focusIndex < this.games.length) {
      return this.games[this.focusIndex];
    }
    return this.games[0];
  }

  private moveFocus(dx: number, dy: number): void {
    const n: number = this.games.length + 1;
    if (n <= 0) return;
    let i: number = this.focusIndex;
    if (this.landscape) {
      // Single horizontal focus dock: left/right walks smoothly across all games + add tile
      if (dx !== 0) {
        i = Math.max(0, Math.min(n - 1, i + dx));
      } else if (dy !== 0) {
        return;
      }
      this.focusIndex = i;
      return;
    }
    const cols: number = this.columns;
    if (dx !== 0) {
      const row: number = Math.floor(i / cols);
      const col: number = i % cols;
      const want: number = col + dx;
      if (want < 0 || want >= cols) return;
      const target: number = row * cols + want;
      if (target >= n) return;
      i = target;
    } else if (dy !== 0) {
      const target: number = i + dy * cols;
      if (target < 0) return;
      if (target >= n) {
        const last: number = n - 1;
        if (Math.floor(i / cols) === Math.floor(last / cols)) return;
        i = last;
      } else {
        i = target;
      }
    }
    this.focusIndex = i;
  }

  private activate(cell: Cell, index: number): void {
    if (cell.isAdd) {
      this.focusIndex = index;
      this.pickPack();
      return;
    }
    // First tap focuses the game (updating Hero Spotlight & ambient blur smoothly); second tap opens details
    if (this.landscape && this.focusIndex !== index) {
      this.focusIndex = index;
      return;
    }
    this.focusIndex = index;
    this.openDetailByTitle((cell.game as GameEntry).titleId);
  }

  private launch(g: GameEntry): void {
    if (this.launchingTitle.length > 0 || this.deletingTitle.length > 0) return;
    if (!isStartable(g.root)) {
      this.showToast('游戏数据不完整，请重新导入');
      return;
    }
    this.launchingTitle = g.titleId;
    console.info(`library: handing off ${g.titleId} to the game page`);
    this.saveLaunchTarget(g.titleId).then((_v: void) => {
      router.pushUrl({ url: 'pages/Index' }).catch((e: Error) => {
        this.launchingTitle = '';
        this.showToast('无法启动游戏页面');
        console.error(`library: pushUrl failed: ${e.message}`);
      });
    });
  }

  private async saveLaunchTarget(titleId: string): Promise<void> {
    try {
      const ctx = this.getUIContext().getHostContext();
      if (!ctx) return;
      const p = await preferences.getPreferences(ctx, 'library');
      p.putSync('launchTitle', titleId);
      await p.flush();
    } catch (e) {
      console.error(`library: could not record the launch target: ${e}`);
    }
  }

  private pickPack(): void {
    this.doPick().then((_ok: void) => {});
  }

  private async doPick(): Promise<void> {
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    let uri: string = '';
    try {
      if (!ctx) return;
      const opt = new picker.DocumentSelectOptions();
      opt.maxSelectNumber = 1;
      opt.fileSuffixFilters = ['Game pack|.nxpk'];
      const p = new picker.DocumentViewPicker(ctx);
      const uris: string[] = await p.select(opt);
      if (!uris || uris.length === 0) return;
      uri = uris[0];
    } catch (e) {
      this.showToast('选择文件失败，请重试');
      return;
    }
    let info: PackInfo;
    try {
      info = readPackHeader(uri);
    } catch (e) {
      this.showToast('这不是游戏包，请选择 .nxpk 文件');
      return;
    }
    const dst: string = gamesDir(files) + '/' + info.title;
    const cur: string = readStamp(dst);
    if (cur.length > 0 && cur === info.stamp) {
      this.showToast('该游戏已是最新版本');
      this.refreshAfterImport(files, info.title);
      return;
    }
    const installed: GameEntry | undefined = this.games.find((g: GameEntry): boolean => g.titleId === info.title);
    if (installed !== undefined && installed.stamp.length > 0) {
      this.pendingUri = uri;
      this.pendingInfo = info;
      this.confirmKind = 'replaceData';
      return;
    }
    await this.runImport(files, uri, info);
  }

  private async runImport(files: string, uri: string, info: PackInfo): Promise<void> {
    const dst: string = gamesDir(files) + '/' + info.title;
    ImportStatus.begin(info.title, info.title, 80 + info.tarSize);
    this.importPct = 0;
    this.importName = info.title;
    this.importDone = 0;
    this.importTotal = 80 + info.tarSize;
    this.importRemaining = '';
    this.importFile = '';
    this.showPanel = true;
    this.importCancelled = false;
    this.startImportTimer();
    try {
      const n: number = await importPack(uri, dst, info, (p: ImportProgress) => {
        ImportStatus.tick(p.bytes, 'unpack', p.currentName);
        this.importFile = p.currentName;
      });
      writeStamp(dst, info.stamp);
      writeMeta(dst, info.stamp, readPackName(dst), ImportStatus.doneBytes, true, '', readPackNameZh(dst));
      // 系统语言: a freshly imported game gets the current language in its env.txt right away.
      const langCtx = this.getUIContext().getHostContext();
      if (langCtx) applySysLangToGame(dst, readSysLangSync(langCtx));
      ImportStatus.finish();
      this.stopImportTimer();
      this.importPct = 100;
      this.showPanel = false;
      this.showToast(`已导入 ${info.title}（${n} 个文件）`);
      this.refreshAfterImport(files, info.title);
    } catch (e) {
      const raw: string = e instanceof Error ? e.message : JSON.stringify(e);
      ImportStatus.fail(this.humanError(raw));
      this.stopImportTimer();
      this.showPanel = false;
      if (this.importCancelled) {
        this.showToast('已取消导入，下次会从断点继续');
      } else {
        this.showToast(this.humanError(raw));
      }
    }
  }

  private refreshAfterImport(files: string, titleId: string): void {
    this.reload();
    const idx: number = this.games.findIndex((g: GameEntry): boolean => g.titleId === titleId);
    if (idx >= 0) this.focusIndex = idx;
  }

  private startImportTimer(): void {
    if (this.importTimer !== -1) clearInterval(this.importTimer);
    this.importTimer = setInterval(() => {
      this.importPct = ImportStatus.percent();
      this.importDone = ImportStatus.doneBytes;
      this.importTotal = ImportStatus.totalBytes;
      this.importRemaining = ImportStatus.remaining();
      if (this.importCancelled) ImportStatus.error = 'cancelled';
    }, 2000);
  }

  private stopImportTimer(): void {
    if (this.importTimer !== -1) {
      clearInterval(this.importTimer);
      this.importTimer = -1;
    }
  }

  private humanError(raw: string): string {
    if (raw.includes('2300023') || raw.toLowerCase().includes('enospc')) return '存储空间不足，清理后重试';
    if (raw.includes('2300028')) return '传输超时，下次会从断点继续';
    if (raw.includes('2300018')) return '网络中断，下次会从断点继续';
    if (raw.includes('NXPK')) return '这不是游戏包，请选择 .nxpk 文件';
    return `导入失败：${raw.substring(0, 60)}`;
  }

  private onConfirm(): void {
    const kind: string = this.confirmKind;
    this.confirmKind = '';
    if (kind === 'replaceData') {
      const ctx = this.getUIContext().getHostContext();
      const files: string = ctx?.filesDir ?? '';
      const uri: string = this.pendingUri;
      const info: PackInfo = this.pendingInfo as PackInfo;
      this.pendingUri = '';
      this.pendingInfo = null;
      if (uri.length > 0 && info !== null) {
        this.runImport(files, uri, info).then((_v: void) => {});
      }
    }
  }

  private onCancelConfirm(): void {
    this.confirmKind = '';
    this.pendingUri = '';
    this.pendingInfo = null;
  }

  private pendingTitle(): string {
    const installed: GameEntry | undefined =
      this.games.find((g: GameEntry): boolean => this.pendingInfo !== null && g.titleId === this.pendingInfo.title);
    return installed !== undefined ? installed.name : (this.pendingInfo !== null ? this.pendingInfo.title : '');
  }

  private openDetail(g: GameEntry): void {
    dmhost.log(`library: openDetail ${g.titleId} (${g.name})`);
    this.detailGame = g;
    this.detailVersion = gameVersion(g.root);
    this.detailCheatCount = listCheatFiles(g.root).length;
    this.detailVerifyNote = '';
    this.detailVerifyOk = true;
    this.detailVerifying = false;
    this.detailVisible = true;
  }

  private async importCheatForDetail(): Promise<void> {
    const g: GameEntry | null = this.detailGame;
    if (g === null || this.saveBusy) return;
    const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
    if (!ctx) return;
    this.saveBusy = true;
    try {
      const saved: string = await importCheatWithPicker(ctx, g.root, '');
      if (saved.length > 0) {
        this.detailCheatCount = listCheatFiles(g.root).length;
        this.saveNote = `已导入金手指：${saved}（进游戏后在快捷菜单启用）`;
        this.showToast(`已导入金手指 ${saved}`);
      }
    } catch (e) {
      this.saveNote = '导入金手指失败：' + (e instanceof Error ? e.message : JSON.stringify(e));
    } finally {
      this.saveBusy = false;
    }
  }

  private openDetailByTitle(titleId: string): void {
    const hit: GameEntry | undefined = this.games.find((g: GameEntry): boolean => g.titleId === titleId);
    if (hit !== undefined) {
      this.openDetail(hit);
      return;
    }
    dmhost.log(`library: openDetailByTitle ${titleId}: not in the list any more`);
  }

  private setKept(on: boolean): void {
    const g: GameEntry | null = this.detailGame;
    if (g === null) return;
    const ok: boolean = setKept(g.root, on);
    this.showToast(ok ? (on ? '已锁定这个构建' : '已解锁') : '无法写入锁定标记');
    if (!ok) return;
    this.reload();
    const again: GameEntry | undefined = this.games.find((x: GameEntry): boolean => x.titleId === g.titleId);
    if (again !== undefined) this.detailGame = again;
  }

  private rebuildDetail(): void {
    const g: GameEntry | null = this.detailGame;
    if (g === null) return;
    this.showToast(`重新构建 ${g.titleId}：运行 porter port，或重新导入这个游戏的 .nxpk`);
  }

  private verifyDetail(): void {
    const g: GameEntry | null = this.detailGame;
    if (g === null) return;
    this.detailVerifying = true;
    setTimeout(() => {
      const r: VerifyResult = verifyGame(g.root);
      this.detailVerifyNote = r.detail;
      this.detailVerifyOk = r.ok;
      this.detailVerifying = false;
      console.info(`library: verify ${g.titleId} -> ${r.ok ? 'ok' : r.detail}`);
    }, 80);
  }

  private askDelete(): void {
    const g: GameEntry | null = this.detailGame;
    if (g === null) return;
    this.pendingDelete = g.titleId;
    this.confirmKind = 'deleteGame';
  }

  private doDelete(titleId: string): void {
    if (this.deletingTitle.length > 0 || titleId.length === 0) return;
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    const g: GameEntry | undefined = this.games.find((x: GameEntry): boolean => x.titleId === titleId);
    const label: string = g !== undefined ? displayName(g) : titleId;
    this.deletingTitle = titleId;
    this.detailVisible = false;
    this.detailGame = null;
    this.showToast(`正在删除 ${label}…`);
    deleteGameAsync(files, titleId).then((ok: boolean) => {
      console.info(`library: delete ${titleId} -> ${ok}`);
      this.deletingTitle = '';
      this.reload();
      this.showToast(ok ? `已删除 ${label}` : '删除失败，请重试');
    }).catch((e: Error) => {
      console.error(`library: delete ${titleId} failed: ${e}`);
      this.deletingTitle = '';
      this.reload();
      this.showToast('删除失败，请重试');
    });
  }

  private deleteBody(): string {
    const g: GameEntry | undefined = this.games.find((x: GameEntry): boolean => x.titleId === this.pendingDelete);
    if (g === undefined) return '将删除该游戏的数据。存档不受影响。';
    return `${g.name} 占用 ${humanSize(g.sizeBytes)}。删除后需要重新导入才能再玩。存档不受影响。`;
  }

  private exportSave(): void {
    const g: GameEntry | null = this.detailGame;
    if (g === null || this.saveBusy) return;
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    this.saveBusy = true;
    this.saveNote = '正在导出存档…';
    this.doExport(files, g).then((_v: void) => {
      this.saveBusy = false;
    }).catch((e: Error) => {
      this.saveBusy = false;
      this.saveNote = '';
      this.showToast(`导出失败：${e.message}`);
    });
  }

  private async doExport(files: string, g: GameEntry): Promise<void> {
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return;
    const root: string = saveDir(files, g.titleId);
    const bytes: number = saveSize(root);
    if (bytes === 0) {
      this.saveBusy = false;
      this.saveNote = '';
      this.showToast('这个游戏还没有存档');
      return;
    }
    const d: Date = new Date();
    const stamp: string = `${d.getFullYear()}${String(d.getMonth() + 1).padStart(2, '0')}${String(d.getDate()).padStart(2, '0')}`;
    const safe: string = g.name.replace(/[\\/:*?"<>|]/g, '_').substring(0, 40);
    const opt = new picker.DocumentSaveOptions();
    opt.newFileNames = [`${safe}-${stamp}.nxsave`];
    opt.fileSuffixChoices = ['.nxsave'];
    const p = new picker.DocumentViewPicker(ctx);
    const uris: string[] = await p.save(opt);
    if (!uris || uris.length === 0) {
      this.saveBusy = false;
      this.saveNote = '';
      return;
    }
    const n: number = packSave(root, uris[0], g.titleId, (pr: SaveProgress) => {
      this.saveNote = `正在导出 ${pr.files} 个文件…`;
    });
    this.saveBusy = false;
    this.saveNote = `已导出 ${n} 个文件`;
    this.showToast(`已导出 ${g.name} 的存档（${humanSize(bytes)}）`);
  }

  private importSave(): void {
    const g: GameEntry | null = this.detailGame;
    if (g === null || this.saveBusy) return;
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return;
    const opt = new picker.DocumentSelectOptions();
    opt.maxSelectNumber = 1;
    const p = new picker.DocumentViewPicker(ctx);
    p.select(opt).then((uris: string[]) => {
      if (!uris || uris.length === 0) return;
      const uri: string = uris[0];
      let info: SaveInfo;
      try {
        info = readSaveHeader(uri);
      } catch (e) {
        this.showToast('这不是存档文件（没有 NXSAVE 头）');
        return;
      }
      if (info.title !== g.titleId) {
        this.showToast(`这是 ${info.title} 的存档，不是这个游戏的`);
        return;
      }
      this.pendingSaveUri = uri;
      this.pendingSaveTitle = g.titleId;
      this.confirmKind = 'importSave';
    }).catch((_e: Error) => {
      this.showToast('选择文件失败');
    });
  }

  private importSaveBody(): string {
    const g: GameEntry | undefined = this.games.find((x: GameEntry): boolean => x.titleId === this.pendingSaveTitle);
    const name: string = g !== undefined ? g.name : this.pendingSaveTitle;
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    const keep: boolean = hasBackup(backupDir(files, this.pendingSaveTitle));
    return keep
      ? `将用文件里的进度替换 ${name} 当前的存档。当前存档会先备份，可以再导入回来。`
      : `将用文件里的进度替换 ${name} 当前的存档。当前存档会先备份到 ${name}.backup，可以再导入回来。`;
  }

  private doImportSave(): void {
    const uri: string = this.pendingSaveUri;
    const titleId: string = this.pendingSaveTitle;
    this.pendingSaveUri = '';
    this.pendingSaveTitle = '';
    if (uri.length === 0) return;
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    this.saveBusy = true;
    this.saveNote = '正在导入存档…';
    setTimeout(() => {
      try {
        const n: number = importSave(uri, saveDir(files, titleId), titleId, backupDir(files, titleId),
          (pr: SaveProgress) => {
            this.saveNote = `正在导入 ${pr.files} 个文件…`;
          });
        this.saveBusy = false;
        this.saveNote = `已导入 ${n} 个文件，重新进入游戏生效`;
        this.showToast('存档已导入，重新进入游戏生效');
        this.detailGame = this.games.find((x: GameEntry): boolean => x.titleId === titleId) ?? this.detailGame;
      } catch (e) {
        const why: string = e instanceof Error ? e.message : JSON.stringify(e);
        this.saveBusy = false;
        this.saveNote = '';
        this.showToast(`导入失败：${why}`);
      }
    }, 60);
  }

  private showToast(msg: string): void {
    this.toast = msg;
    if (this.toastTimer !== -1) clearTimeout(this.toastTimer);
    this.toastTimer = setTimeout(() => {
      this.toast = '';
      this.toastTimer = -1;
    }, 3000);
  }

  private cardState(g: GameEntry, index: number): CardState {
    if (this.launchingTitle === g.titleId) return CardState.Launching;
    if (!g.hasData) return CardState.Incomplete;
    if (this.focusIndex === index) return CardState.Focus;
    return CardState.Idle;
  }

  private ambientHue(): string {
    const fg: GameEntry | null = this.focusedGame();
    if (fg === null) return '#334155';
    return CoverPalette.forTitle(fg.titleId);
  }

  /** Borderless Theatre Hero Spotlight showcasing the untouched 1:1 parsed icon.jpg. */
  @Builder
  heroStrip(g: GameEntry) {
    Row({ space: Space.s6 }) {
      // Untouched 1:1 squircle icon floating with subtle colored ambient shadow
      Stack({ alignContent: Alignment.Center }) {
        if (g.iconPath.length > 0) {
          Image(imageUriFor(g.iconPath))
            .width('100%')
            .height('100%')
            .objectFit(ImageFit.Cover)
            .interpolation(ImageInterpolation.High)
        } else {
          Column() {
            Circle({ width: 10, height: 10 })
              .fill(CoverPalette.forTitle(g.titleId))
              .shadow({ radius: 16, color: CoverPalette.forTitle(g.titleId), offsetX: 0, offsetY: 0 })
            Blank()
            Text(displayName(g))
              .fontSize(Font.label)
              .fontWeight(FontWeight.Medium)
              .fontColor(TextToken.primary)
              .maxLines(2)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
          }
          .width('100%')
          .height('100%')
          .padding(Space.s4)
          .alignItems(HorizontalAlign.Start)
          .linearGradient({
            angle: 155,
            colors: [
              [CoverPalette.rgba(CoverPalette.forTitle(g.titleId), 0.34), 0.0],
              ['rgba(16,21,32,0.96)', 0.6],
              ['rgba(8,10,16,0.98)', 1.0]
            ]
          })
        }
      }
      .width(this.viewHeight > 0 && this.viewHeight < 460 ? 118 : 148)
      .height(this.viewHeight > 0 && this.viewHeight < 460 ? 118 : 148)
      .flexShrink(0)
      .borderRadius(this.viewHeight > 0 && this.viewHeight < 460 ? 26 : 32)
      .clip(true)
      .border({
        width: 1,
        color: 'rgba(255,255,255,0.18)',
        radius: this.viewHeight > 0 && this.viewHeight < 460 ? 26 : 32
      })
      .shadow({
        radius: 36,
        color: CoverPalette.rgba(CoverPalette.forTitle(g.titleId), 0.50),
        offsetX: 0,
        offsetY: 14
      })
      .onClick(() => this.openDetailByTitle(g.titleId))

      Column({ space: 10 }) {
        Row({ space: 8 }) {
          Text(isSwitch2(g.titleId) ? 'S2' : 'S1')
            .fontSize(Font.micro)
            .fontWeight(FontWeight.Bold)
            .fontColor(isSwitch2(g.titleId) ? Platform.s2Text : Platform.s1Text)
            .padding({ left: 8, right: 8, top: 3, bottom: 3 })
            .backgroundColor(isSwitch2(g.titleId) ? Platform.s2Bg : Platform.s1Bg)
            .borderRadius(Radius.full)

          Text(humanSize(g.sizeBytes))
            .fontSize(Font.caption)
            .fontColor(TextToken.secondary)

          if (perfBadge(g.perf).length > 0) {
            Text(`· ${perfBadge(g.perf)}`)
              .fontSize(Font.caption)
              .fontWeight(FontWeight.Medium)
              .fontColor(perfGrade(g.perf) === 'good' ? Semantic.success
                : (perfGrade(g.perf) === 'fair' ? Semantic.warning : Semantic.danger))
          }

          Row({ space: 4 }) {
            Circle({ width: 6, height: 6 })
              .fill(g.hasData ? Semantic.success : Semantic.warning)
            Text(g.hasData ? '可运行' : '数据不完整')
              .fontSize(Font.caption)
              .fontColor(g.hasData ? TextToken.secondary : Semantic.warning)
          }
          .alignItems(VerticalAlign.Center)
        }

        Text(displayName(g))
          .fontSize(this.viewHeight > 0 && this.viewHeight < 460 ? 26 : 32)
          .fontWeight(FontWeight.Bold)
          .fontColor('#FFFFFF')
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .width('100%')
          .textAlign(TextAlign.Start)

        Row({ space: Space.s3 }) {
        Button() {
          Row({ space: 8 }) {
            Polygon({ width: 11, height: 12 })
              .points([[1, 0], [11, 6], [1, 12]])
              .fill('#05070B')
            Text('开始游戏')
              .fontSize(Font.label)
              .fontWeight(FontWeight.Bold)
              .fontColor('#05070B')
          }
          .alignItems(VerticalAlign.Center)
        }
          .backgroundColor('#F8FAFC')
          .borderRadius(Radius.full)
          .height(42)
          .padding({ left: Space.s6, right: Space.s6 })
          .shadow(g.hasData
            ? { radius: 24, color: CoverPalette.rgba(CoverPalette.forTitle(g.titleId), 0.36), offsetX: 0, offsetY: 6 }
            : { radius: 0, color: 'rgba(0,0,0,0)', offsetX: 0, offsetY: 0 })
          .enabled(g.hasData && this.launchingTitle.length === 0)
          .opacity(g.hasData ? 1 : 0.45)
          .onClick(() => this.launch(g))
          .accessibilityText('开始游戏')
          .accessibilityRole(AccessibilityRoleType.BUTTON)

          Button('详情')
            .fontSize(Font.label)
            .fontWeight(FontWeight.Medium)
            .fontColor(TextToken.primary)
            .backgroundColor('rgba(255,255,255,0.08)')
            .border({ width: 1, color: 'rgba(255,255,255,0.16)', radius: Radius.full })
            .borderRadius(Radius.full)
            .height(42)
            .padding({ left: Space.s5, right: Space.s5 })
            .onClick(() => this.openDetailByTitle(g.titleId))
        }
        .alignItems(VerticalAlign.Center)
        .padding({ top: 4 })
      }
      .layoutWeight(1)
      .alignItems(HorizontalAlign.Start)
    }
    .width('100%')
    .padding({
      left: Space.s6,
      right: Space.s6,
      top: this.viewHeight > 0 && this.viewHeight < 460 ? Space.s3 : Space.s5,
      bottom: this.viewHeight > 0 && this.viewHeight < 460 ? Space.s2 : Space.s4
    })
    .alignItems(VerticalAlign.Center)
  }

  build() {
    Stack() {
      // Full-bleed living cinema ambient backdrop: flows seamlessly behind the transparent TopBar!
      if (this.focusedGame() !== null && (this.focusedGame() as GameEntry).iconPath.length > 0) {
        Image(imageUriFor((this.focusedGame() as GameEntry).iconPath))
          .width('100%')
          .height('100%')
          .objectFit(ImageFit.Cover)
          .blur(62)
          .opacity(0.46)
          .scale({ x: 1.18, y: 1.18 })
          .animation({ duration: Motion.duration(520), curve: Motion.curve })
      }

      Column()
        .width('100%')
        .height('100%')
        .radialGradient({
          center: ['22%', '36%'],
          radius: '75%',
          colors: [
            [CoverPalette.rgba(this.ambientHue(), 0.36), 0.0],
            ['rgba(5,7,11,0.0)', 1.0]
          ]
        })
        .animation({ duration: Motion.duration(520), curve: Motion.curve })

      Column()
        .width('100%')
        .height('100%')
        .linearGradient({
          angle: 180,
          colors: [
            ['rgba(5,7,11,0.18)', 0.0],
            ['rgba(5,7,11,0.28)', 0.45],
            ['rgba(5,7,11,0.82)', 1.0]
          ]
        })
        .animation({ duration: Motion.duration(520), curve: Motion.curve })

      Column() {
        TopBar({
          showAdd: !this.loading && this.activeTab === 'library',
          barHeight: this.landscape ? 48 : 52,
          activeTab: this.activeTab,
          showTabs: true,
          downloadActive: this.remoteBusy,
          updateVersion: this.updateRelease !== null ? this.updateRelease.version : '',
          showGuide: true,
          onTabChange: (tab: string) => {
            this.activeTab = tab;
          },
          onAdd: () => this.pickPack(),
          onSettings: () => {
            router.pushUrl({ url: 'pages/SettingsPage' }).catch(() => {
              this.showToast('无法打开设置');
            });
          },
          onOpenUpdate: () => { this.updateModalOpen = true; },
          onOpenGuide: () => { this.onboardingVisible = true; }
        })

        // Import / remote download progress strip (updates live as a quiet TopBar capsule)
        if (this.importPct > 0 && this.importPct < 100 && this.importName.length > 0) {
          ImportBanner({ percent: this.importPct, gameName: this.importName })
        } else if (this.remoteBusy && this.remotePct > 0) {
          ImportBanner({ percent: this.remotePct, gameName: this.remoteName })
        }

        if (this.activeTab === 'downloads') {
          RemotePacksSection({
            onImported: () => { this.reload(); },
            onOpenSettings: () => {
              router.pushUrl({ url: 'pages/SettingsPage' }).catch(() => {
                this.showToast('无法打开设置');
              });
            }
          })
        } else if (this.loading) {
          Row({ space: Space.s4 }) {
            ForEach([0, 1, 2, 3], (i: number) => {
              Column()
                .width(this.coverSize > 0 ? this.coverSize : 140)
                .height(this.coverSize > 0 ? this.coverSize : 140)
                .backgroundColor(Bg.card)
                .borderRadius(30)
                .opacity(0.45)
            }, (i: number) => `${i}`)
          }
          .padding(Space.s5)
          .layoutWeight(1)
          .alignItems(VerticalAlign.Top)
        } else if (this.games.length === 0) {
          Column() {
            EmptyState({
              onAdd: () => this.pickPack(),
              onGuide: () => { this.activeTab = 'downloads'; }
            })
          }
          .width('100%')
          .layoutWeight(1)
          .justifyContent(FlexAlign.Center)
        } else {
          if (this.focusedGame() !== null) {
            Column() {
              HeroSpotlight({
                game: this.focusedGame() as GameEntry,
                compact: this.landscape && this.viewHeight > 0 && this.viewHeight < 460,
                portrait: !this.landscape,
                launching: this.launchingTitle.length > 0 && this.launchingTitle === (this.focusedGame() as GameEntry).titleId,
                onLaunch: () => {
                  const fg: GameEntry | null = this.focusedGame();
                  if (fg !== null) this.launch(fg);
                },
                onDetail: () => {
                  const fg: GameEntry | null = this.focusedGame();
                  if (fg !== null) this.openDetailByTitle(fg.titleId);
                }
              })
            }
            .layoutWeight(this.landscape ? 1 : 0)
            .width('100%')
            .justifyContent(FlexAlign.Center)
          }

          if (this.landscape) {
            this.dock()
            this.hintBar()
          } else {
            this.grid()
          }
        }
      }
      .width('100%')
      .height('100%')

      // Compact floating post-crash recovery pill (bottom-right, never spans full width or crowds the grid)
      if (this.lastCrash !== null && this.activeTab === 'library') {
        Row() {
          CrashRecoveryCard({
            crash: this.lastCrash,
            onExport: () => {
              if (this.lastCrash !== null) {
                const tid: string = this.lastCrash.titleId;
                const hit: GameEntry | undefined = this.games.find((g: GameEntry): boolean => g.titleId === tid);
                this.reportTitleId = tid;
                this.reportGameName = hit !== undefined ? displayName(hit) : tid;
                this.reportVisible = true;
              }
            },
            onDismiss: () => {
              const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
              if (this.lastCrash !== null) {
                ackCrash(ctx, this.lastCrash).then(() => {});
              }
              this.lastCrash = null;
            }
          })
        }
        .position({ right: Space.s5, bottom: Space.s4 })
        .zIndex(Z.sticky)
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

      // Import detail sheet
      if (this.showPanel && this.importName.length > 0) {
        Column() {
          Blank()
          ImportPanel({
            percent: this.importPct,
            doneBytes: this.importDone,
            totalBytes: this.importTotal,
            remaining: this.importRemaining,
            currentFile: this.importFile,
            gameName: this.importName,
            onBackground: () => { this.showPanel = false; },
            onCancel: () => { this.confirmKind = 'cancelImport'; }
          })
        }
        .width('100%')
        .height('100%')
        .zIndex(Z.sheet)
      }

      // First-launch 3-step interactive onboarding guide
      OnboardingWizard({
        visible: this.onboardingVisible,
        onFinish: (goDownloads: boolean) => { this.completeOnboarding(goDownloads); }
      })

      ConfirmDialog({
        visible: this.confirmKind.length > 0,
        title: this.confirmKind === 'replaceData' ? '更新游戏数据？'
          : (this.confirmKind === 'deleteGame' ? '删除游戏？'
            : (this.confirmKind === 'importSave' ? '导入存档？' : '取消导入？')),
        body: this.confirmKind === 'replaceData'
          ? `${this.pendingTitle()} 已安装。新数据包将替换旧数据。存档不受影响。`
          : (this.confirmKind === 'deleteGame' ? this.deleteBody()
            : (this.confirmKind === 'importSave' ? this.importSaveBody()
              : '已下载的部分将保留，下次导入从断点继续。')),
        confirmLabel: this.confirmKind === 'replaceData' ? '替换'
          : (this.confirmKind === 'deleteGame' ? '删除'
            : (this.confirmKind === 'importSave' ? '导入' : '取消导入')),
        cancelLabel: this.confirmKind === 'replaceData' ? '取消'
          : (this.confirmKind === 'deleteGame' ? '取消'
            : (this.confirmKind === 'importSave' ? '取消' : '继续导入')),
        destructive: this.confirmKind === 'replaceData' || this.confirmKind === 'deleteGame',
        onConfirm: () => {
          if (this.confirmKind === 'deleteGame') {
            const t: string = this.pendingDelete;
            this.pendingDelete = '';
            this.confirmKind = '';
            this.doDelete(t);
          } else if (this.confirmKind === 'importSave') {
            this.confirmKind = '';
            this.doImportSave();
          } else {
            this.onConfirm();
          }
        },
        onCancel: () => {
          if (this.confirmKind === 'cancelImport') this.importCancelled = true;
          if (this.confirmKind === 'deleteGame') this.pendingDelete = '';
          if (this.confirmKind === 'importSave') {
            this.pendingSaveUri = '';
            this.pendingSaveTitle = '';
          }
          this.onCancelConfirm();
        }
      })

      GameDetailSheet({
        visible: this.detailVisible,
        game: this.detailGame,
        version: this.detailVersion,
        verifyNote: this.detailVerifyNote,
        verifyOk: this.detailVerifyOk,
        verifying: this.detailVerifying,
        landscape: this.landscape,
        saveBusy: this.saveBusy,
        saveNote: this.saveNote,
        cheatCount: this.detailCheatCount,
        onExportSave: () => this.exportSave(),
        onImportSave: () => this.importSave(),
        onImportCheat: () => this.importCheatForDetail(),
        onLaunch: () => {
          const g: GameEntry | null = this.detailGame;
          if (g === null) return;
          if (!isStartable(g.root)) {
            this.showToast('游戏数据不完整，请重新导入');
            return;
          }
          this.detailVisible = false;
          this.launch(g);
        },
        onVerify: () => this.verifyDetail(),
        onKeptChange: (on: boolean) => this.setKept(on),
        onRebuild: () => this.rebuildDetail(),
        onDelete: () => this.askDelete(),
        onClose: () => {
          this.detailVisible = false;
          this.detailGame = null;
        }
      })

      ReportSheet({
        visible: this.reportVisible,
        titleId: this.reportTitleId,
        gameName: this.reportGameName,
        inGame: false,
        onClose: () => {
          this.reportVisible = false;
          if (this.lastCrash !== null && this.lastCrash.titleId === this.reportTitleId) {
            const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
            ackCrash(ctx, this.lastCrash).then(() => {});
            this.lastCrash = null;
          }
        }
      })

      if (this.updateModalOpen && this.updateRelease !== null) {
        UpdateModal({
          currentVersion: getBuildInfo().versionName,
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
            if (rel !== null) {
              const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
              dismissUpdateVersion(ctx, rel.version).then(() => {});
              this.showToast(`已忽略 v${rel.version}`);
            }
          },
          onClose: () => { this.updateModalOpen = false; }
        })
      }
    }
    .id('dm_library_root')
    .width('100%')
    .height('100%')
    .backgroundColor(Bg.base)
    .onAppear(() => {
      try { this.getUIContext().getFocusController().requestFocus('dm_library_root'); } catch (e) {}
    })
    .onAreaChange((_o: Area, n: Area) => {
      this.relayout(n.width as number, n.height as number);
    })
    .focusable(true)
    .defaultFocus(true)
    .onKeyEvent((e: KeyEvent) => {
      if (e.type !== KeyType.Down) return;
      dmhost.log(`library key: code=${e.keyCode} deviceId=${e.deviceId}`);
      if (this.detailVisible && this.detailGame !== null) {
        if (e.keyCode === 2301 || e.keyCode === 2054 || e.keyCode === 2052 || e.keyCode === 2312) {
          const g: GameEntry = this.detailGame;
          if (isStartable(g.root)) {
            this.detailVisible = false;
            this.launch(g);
          }
          return;
        }
        if (e.keyCode === 2302 || e.keyCode === 2053 || e.keyCode === 1) {
          this.detailVisible = false;
          this.detailGame = null;
          return;
        }
        return;
      }
      const cells: Cell[] = this.cells();
      if (cells.length === 0) return;
      if (e.keyCode === 2014) { this.moveFocus(-1, 0); return; }
      if (e.keyCode === 2015) { this.moveFocus(1, 0); return; }
      if (e.keyCode === 2012) { this.moveFocus(0, -1); return; }
      if (e.keyCode === 2013) { this.moveFocus(0, 1); return; }
      if (e.keyCode === 2054 || e.keyCode === 2052 || e.keyCode === 2301 || e.keyCode === 2312) {
        const i: number = Math.min(this.focusIndex, cells.length - 1);
        this.activate(cells[i], i);
      }
    })
    .onFocusAxisEvent((event: FocusAxisEvent) => {
      if (this.detailVisible) return;
      const cells: Cell[] = this.cells();
      if (cells.length === 0) return;
      const hx: number = event.axisMap.get(AxisModel.ABS_HAT0X) ?? 0;
      const hy: number = event.axisMap.get(AxisModel.ABS_HAT0Y) ?? 0;
      if (hx !== 0 || hy !== 0) dmhost.log(`library axis: hatX=${hx} hatY=${hy}`);
      if (hx < -0.5) this.moveFocus(-1, 0);
      else if (hx > 0.5) this.moveFocus(1, 0);
      if (hy < -0.5) this.moveFocus(0, -1);
      else if (hy > 0.5) this.moveFocus(0, 1);
    })
  }

  private cellKey(g: GameEntry): string {
    return g.titleId + (g.kept ? ':k' : '') + (g.stale ? ':s' : '') + (g.iconPath.length ? ':i' : '');
  }

  @Builder
  keyCap(label: string) {
    Text(label)
      .fontSize(9.5)
      .fontColor('rgba(255,255,255,0.68)')
      .padding({ left: 5, right: 5, top: 1, bottom: 1 })
      .backgroundColor('rgba(255,255,255,0.08)')
      .border({ width: 1, color: 'rgba(255,255,255,0.13)', radius: 4 })
      .borderRadius(4)
  }

  @Builder
  dock() {
    List({ space: 10 }) {
      ForEach(this.cells(), (cell: Cell, index: number) => {
        ListItem() {
          if (cell.isAdd) {
            AddGameCard({
              coverSize: this.coverSize,
              focused: this.focusIndex === index,
              dockCompact: true,
              onActivate: () => this.activate(cell, index)
            })
          } else {
            GameCard({
              name: displayName(cell.game as GameEntry),
              titleId: (cell.game as GameEntry).titleId,
              sizeLabel: humanSize((cell.game as GameEntry).sizeBytes),
              iconPath: (cell.game as GameEntry).iconPath,
              coverSize: this.coverSize,
              dockCompact: true,
              state: this.cardState(cell.game as GameEntry, index),
              badges: badgesFor(cell.game as GameEntry, { save: false }),
              badgeSlots: 2,
              perfLabel: perfBadge((cell.game as GameEntry).perf),
              perfGrade: perfGrade((cell.game as GameEntry).perf),
              onActivate: () => this.activate(cell, index),
              onDetails: () => this.openDetailByTitle((cell.game as GameEntry).titleId)
            })
          }
        }
        .padding({ top: 10, bottom: 2 })
      }, (cell: Cell, _index: number) => cell.isAdd ? 'add' : this.cellKey(cell.game as GameEntry))
    }
    .listDirection(Axis.Horizontal)
    .scrollBar(BarState.Off)
    .alignListItem(ListItemAlign.End)
    .focusable(false)
    .clip(false)
    .width('100%')
    .height(Math.round(this.coverSize * 1.22) + 38)
    .padding({ left: 48, right: 48, top: 2, bottom: 2 })
  }

  @Builder
  hintBar() {
    Row() {
      Row({ space: 14 }) {
        Row({ space: 4 }) { this.keyCap('←'); this.keyCap('→'); Text('切换游戏').fontSize(10).fontColor('rgba(255,255,255,0.36)') }
        Row({ space: 4 }) { this.keyCap('Enter'); Text('启动').fontSize(10).fontColor('rgba(255,255,255,0.36)') }
        Row({ space: 4 }) { this.keyCap('再点'); Text('详情').fontSize(10).fontColor('rgba(255,255,255,0.36)') }
        Row({ space: 4 }) { this.keyCap('?'); Text('新手引导').fontSize(10).fontColor('rgba(255,255,255,0.36)') }
      }
      .alignItems(VerticalAlign.Center)
      Blank()
      Text('原图零裁切 · 环境自动取色')
        .fontSize(10)
        .fontColor('rgba(255,255,255,0.28)')
    }
    .width('100%')
    .height(26)
    .padding({ left: 52, right: 52, bottom: 6 })
    .alignItems(VerticalAlign.Center)
  }

  @Builder
  grid() {
    Grid() {
      ForEach(this.cells(), (cell: Cell, index: number) => {
        GridItem() {
          if (cell.isAdd) {
            AddGameCard({
              coverSize: this.coverSize,
              focused: this.focusIndex === index,
              onActivate: () => this.activate(cell, index)
            })
          } else {
            GameCard({
              name: displayName(cell.game as GameEntry),
              titleId: (cell.game as GameEntry).titleId,
              sizeLabel: humanSize((cell.game as GameEntry).sizeBytes),
              iconPath: (cell.game as GameEntry).iconPath,
              coverSize: this.coverSize,
              state: this.cardState(cell.game as GameEntry, index),
              badges: badgesFor(cell.game as GameEntry, { save: false }),
              badgeSlots: this.columns >= 4 ? 2 : 3,
              perfLabel: perfBadge((cell.game as GameEntry).perf),
              perfGrade: perfGrade((cell.game as GameEntry).perf),
              onActivate: () => this.activate(cell, index),
              onDetails: () => this.openDetailByTitle((cell.game as GameEntry).titleId)
            })
          }
        }
      }, (cell: Cell, _index: number) => cell.isAdd ? 'add' : this.cellKey(cell.game as GameEntry))
    }
    .columnsTemplate(this.columnsTemplate())
    .columnsGap(22)
    .rowsGap(22)
    .width('100%')
    .layoutWeight(1)
    .padding({ left: Space.s6, right: Space.s6, top: Space.s4, bottom: Space.s6 })
    .scrollBar(BarState.Auto)
  }

  private columnsTemplate(): string {
    const parts: string[] = [];
    for (let i = 0; i < this.columns; i++) parts.push('1fr');
    return parts.join(' ');
  }
}
