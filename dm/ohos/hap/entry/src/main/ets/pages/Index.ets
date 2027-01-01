/*
 * Index.ets --the game page: one full-screen surface with a transparent virtual gamepad over it.
 *
 * The XComponent is the only way to get a native window that VK_OHOS_surface can present to (XComponentType.TEXTURE is not one), and this
 * SDK has no napi_value form of the XComponent callbacks any more, so the surface id is taken from the controller and handed to the native
 * module --the same path the M0 probe proved on the device.
 *
 * Input: the ArkTS layer above the surface is the sole input layer. Its onTouch turns finger positions into the virtual gamepad's
 * sticks and buttons and its onKeyEvent maps a keyboard (for the desk); both push dmhost.setPad, which the native side feeds to
 * player 1's controller (dm_input_set; lock-free atomics, so the UI thread may call it directly). The game reads no touch itself
 * (BOTW), so a full-screen capture is safe.
 *
 * What starts: the game when its files are in the sandbox (files/dm/RomFS and the NSOs in files/dm), otherwise the self-test scene, so the
 * window chain can be checked on any build.
 */
import dmhost from 'libdmhost.so';
import { fileIo as fs } from '@kit.CoreFileKit';
import { util } from '@kit.ArkTS';
import { display } from '@kit.ArkUI';
import { promptAction } from '@kit.ArkUI';
import { resourceManager } from '@kit.LocalizationKit';
import { preferences } from '@kit.ArkData';
import { ConfirmDialog } from '../components/ConfirmDialog';
import { InGameHud } from '../components/InGameHud';
import { InGameDrawer } from '../components/InGameDrawer';
import { PadEditBar } from '../components/PadEditBar';
import { DiagHud } from '../components/DiagHud';
import { ReportSheet } from '../components/ReportSheet';
import { CheatsSheet, readCheatsSnapshot, cheatsSummaryBadge } from '../components/CheatsSheet';
import { exitToLibrary as runExitToLibrary } from '../common/ExitFlow';
import { padBitFor, PAD_KEY_MODE } from './ControllerProbe';
import {
  ControllerConfig,
  FaceLayoutMode,
  AutoHidePadMode,
  defaultControllerConfig,
  cloneControllerConfig,
  loadControllerConfig,
  saveControllerConfig,
  resolvePadButtonBit,
  isMenuKeyCode,
  scalePhysicalAxis,
  listManagedDevices,
  computePlayersMask,
  buildDeviceSlotMap,
  countGamepads
} from '../common/ControllerManager';
import { inputDevice } from '@kit.InputKit';
import { Bg, Surface, Text as TextToken, Semantic, Space, Font, Radius, Size, Z } from '../theme/Tokens';
import { vibrator } from '@kit.SensorServiceKit';
import { http } from '@kit.NetworkKit';
import { picker } from '@kit.CoreFileKit';
import { router } from '@kit.ArkUI';
import { common } from '@kit.AbilityKit';
import { importPack, readPackHeader, readStamp, writeStamp, removeTree, PackInfo, ImportProgress } from './PackImport';
import { packSave, saveDir, SaveProgress } from './SaveData';
import { GameEntry, gamesDir, listGames, deleteGame, humanSize, displayName, imageUriFor, markGameLaunched } from './GameLibrary';
import { applySysLangToGame, readSysLangSync } from '../common/SysLang';

// The dev data import's loopback port (P2.1): devpush.py serves the pack here and `hdc fport` forwards the
// device's 127.0.0.1:IMPORT_PORT to it, so a 14 GB pack reaches the sandbox without a HAP module.
const IMPORT_PORT: number = 28899;

// Button bits mirror dm/host/dm_input.h (1:1 with nn::hid::NpadButton); sticks are ±DM_STICK_MAX with y flipped (up positive).
const DM_BTN_A: number = 1 << 0;
const DM_BTN_B: number = 1 << 1;
const DM_BTN_X: number = 1 << 2;
const DM_BTN_Y: number = 1 << 3;
const DM_BTN_L3: number = 1 << 4;
const DM_BTN_R3: number = 1 << 5;
const DM_BTN_L: number = 1 << 6;
const DM_BTN_R: number = 1 << 7;
const DM_BTN_ZL: number = 1 << 8;
const DM_BTN_ZR: number = 1 << 9;
const DM_BTN_PLUS: number = 1 << 10;
const DM_BTN_MINUS: number = 1 << 11;
const DM_BTN_LEFT: number = 1 << 12;
const DM_BTN_UP: number = 1 << 13;
const DM_BTN_RIGHT: number = 1 << 14;
const DM_BTN_DOWN: number = 1 << 15;
const DM_STICK_MAX: number = 32767;

/** What an in-game report folder says about itself; state.json is written last, as the completeness marker. */
interface ReportState {
  title: string;
  when: number;
  saveFiles: number;
  fps: string;
  frame: number;
  note: string;
}

// Zero-overlap ergonomic 20:9 thumb-arc stick zones (height-bounded in drawStick & inStick)
const LS_CX: number = 0.115;
const LS_CY: number = 0.50;
const LS_R: number = 0.074;
const RS_CX: number = 0.785;
const RS_CY: number = 0.78;
const RS_R: number = 0.066;

// The overlay's touch zones. Priority = array order (first match wins), sticks last so a finger aimed at a button never grabs a stick.
enum PadRole { LS, RS, A, B, X, Y, L, R, ZL, ZR, Plus, Minus, Up, Down, Left, Right, L3, R3 }
interface PadZone {
  role: PadRole;
  cx: number;
  cy: number;
  r: number;
  bit: number;
  label: string;
}
// The serialized zone (preferences): the bit and label are rebuilt from the role on load.
interface SavedZone {
  role: PadRole;
  cx: number;
  cy: number;
  r: number;
}
interface PhysSlotState {
  buttons: number;
  hatBits: number;
  trigBits: number;
  lx: number;
  ly: number;
  rx: number;
  ry: number;
}

@Entry
@Component
struct Index {
  private controller: XComponentController = new XComponentController();
  private started: boolean = false;
  private starting: boolean = false;   // the first start is in flight: a second onLoad (rotation during a multi-GB first staging) must not stage beside it
  // @State, not a plain field: the build() branches on it (the frame-rate badge and the pad only belong to a running
  // game), and a plain field's change does not re-run build - the badge never appeared after startGame set it.
  @State isGame: boolean = false;
  @State status: string = 'dm: waiting for the surface';   // also the only way to tell a screenshot of this window from a blank one (a surface with no frame is black)
  private overlayW: number = 1280;   // the overlay's size in vp: touch is normalized by this, the hit test lives here, the pad draws here
  private overlayH: number = 720;
  private aspect: number = 720 / 1280;   // overlayH / overlayW: zone radii are normalized to the width, so the y arm is r * aspect

  // Virtual gamepad state. Touch events arrive on the UI thread and dmhost.setPad is lock-free, so state is pushed on every change without a
  // timer: the game's controller read sees the newest state (the host holds it in atomics). Buttons are ORed; sticks are per-zone and the
  // most-deflected zone wins, matching the Mac front end's stick semantics.
  private padButtons: number = 0;
  private lx: number = 0;
  private ly: number = 0;
  private rx: number = 0;
  private ry: number = 0;
  // Per-finger tracking: which zone a finger grabbed (id ->role), which button bits it holds, and which finger owns each stick (the last one
  // to press a stick wins). Buttons are ORed from every finger's bits on every push, so two fingers on one button release it only when both lift.
  private fingerZones: Map<number, PadRole> = new Map();
  private fingerButtons: Map<number, number> = new Map();
  private lsOwner: number = -1;
  private rsOwner: number = -1;
  private keyBits: number = 0;   // keyboard button bits (feeds player 1 via setPad)
  private physSlots: PhysSlotState[] = [
    { buttons: 0, hatBits: 0, trigBits: 0, lx: 0, ly: 0, rx: 0, ry: 0 },
    { buttons: 0, hatBits: 0, trigBits: 0, lx: 0, ly: 0, rx: 0, ry: 0 },
    { buttons: 0, hatBits: 0, trigBits: 0, lx: 0, ly: 0, rx: 0, ry: 0 },
    { buttons: 0, hatBits: 0, trigBits: 0, lx: 0, ly: 0, rx: 0, ry: 0 }
  ];
  private ctrlCfg: ControllerConfig = defaultControllerConfig();
  private deviceSlotMap: Map<number, number> = new Map<number, number>();
  @State connectedPads: number = 0;
  @State ctrlFaceLayout: string = 'nintendo';
  @State ctrlAutoHidePad: string = 'dim';
  private axisProbeSeen: Set<number> = new Set<number>();
  private padDeviceChangeCb?: Callback<inputDevice.DeviceListener>;
  // The overlay draws the pad on a Canvas above the surface. CanvasRenderingContext2D/RenderingContextSettings are global declarations.
  private ctx: CanvasRenderingContext2D = new CanvasRenderingContext2D(new RenderingContextSettings(true));

  // ---- P1.4 pad configuration: per-game default from the pack, user layout persisted in preferences ----
  // The zones are the drawn/hit geometry. cx/cy are normalized to the overlay (0..1), r to the width; the y arm is r * aspect.
  // Zones are mutable here: the user's layout (edit mode) moves them, and preferences persist the result per game.
  // Height-bounded zero-overlap 20:9 default zones (verified clear on 842x373 and 1280x720).
  private zones: PadZone[] = [
    { role: PadRole.A, cx: 0.945, cy: 0.51, r: 0.032, bit: DM_BTN_A, label: 'A' },
    { role: PadRole.B, cx: 0.895, cy: 0.63, r: 0.032, bit: DM_BTN_B, label: 'B' },
    { role: PadRole.X, cx: 0.895, cy: 0.39, r: 0.032, bit: DM_BTN_X, label: 'X' },
    { role: PadRole.Y, cx: 0.845, cy: 0.51, r: 0.032, bit: DM_BTN_Y, label: 'Y' },
    { role: PadRole.ZL, cx: 0.065, cy: 0.156, r: 0.029, bit: DM_BTN_ZL, label: 'ZL' },
    { role: PadRole.ZR, cx: 0.935, cy: 0.156, r: 0.029, bit: DM_BTN_ZR, label: 'ZR' },
    { role: PadRole.L, cx: 0.065, cy: 0.264, r: 0.028, bit: DM_BTN_L, label: 'L' },
    { role: PadRole.R, cx: 0.935, cy: 0.264, r: 0.028, bit: DM_BTN_R, label: 'R' },
    { role: PadRole.Plus, cx: 0.63, cy: 0.92, r: 0.024, bit: DM_BTN_PLUS, label: '+' },
    { role: PadRole.Minus, cx: 0.37, cy: 0.92, r: 0.024, bit: DM_BTN_MINUS, label: '−' },
    { role: PadRole.Up, cx: 0.175, cy: 0.705, r: 0.024, bit: DM_BTN_UP, label: 'UP' },
    { role: PadRole.Down, cx: 0.175, cy: 0.895, r: 0.024, bit: DM_BTN_DOWN, label: 'DN' },
    { role: PadRole.Left, cx: 0.133, cy: 0.80, r: 0.024, bit: DM_BTN_LEFT, label: 'LT' },
    { role: PadRole.Right, cx: 0.217, cy: 0.80, r: 0.024, bit: DM_BTN_RIGHT, label: 'RT' },
    { role: PadRole.L3, cx: 0.048, cy: 0.88, r: 0.022, bit: DM_BTN_L3, label: 'L3' },
    { role: PadRole.R3, cx: 0.952, cy: 0.88, r: 0.022, bit: DM_BTN_R3, label: 'R3' },
  ];
  private padLayout: string = 'full';
  @State padOpacity: number = 1.0;
  @State padScale: number = 1.0;
  @State stickDeadzone: number = 0.06;
  @State hapticsEnabled: boolean = true;
  @State floatingStick: boolean = false;
  @State editMode: boolean = false;
  @State activeEditLabel: string = '';
  @State confirmExit: boolean = false;
  @State exiting: boolean = false;
  @State kbdVisible: boolean = false;
  @State kbdTitle: string = '';
  @State kbdSub: string = '';
  @State kbdGuide: string = '';
  @State kbdText: string = '';
  @State kbdMinChars: number = 0;
  @State kbdMaxChars: number = 0;
  private kbdTimer: number = -1;
  @State quickMenuOpen: boolean = false;
  @State reportSheetOpen: boolean = false;
  @State cheatsSheetOpen: boolean = false;
  @State cheatsBadge: string = '未加载';
  @State recording: boolean = false;
  @State padVisible: boolean = true;
  @State audioVolume: number = 100;
  @State audioMuted: boolean = false;
  @State hudRightCorner: boolean = false;
  @State hudMode: number = 1; // 0 = Off, 1 = Compact, 2 = Pro (DiagHud)
  @State aspectMode: string = 'stretch';
  @State surfaceW: Length = '100%';
  @State surfaceH: Length = '100%';
  private physicalPadDim: boolean = false;
  private idleDim: boolean = false;
  private idleTimer: number = -1;
  private lsOriginX: number = LS_CX;
  private lsOriginY: number = LS_CY;
  private rsOriginX: number = RS_CX;
  private rsOriginY: number = RS_CY;
  /** The settings page asked for the pad editor: startOnce turns edit mode on once the pad has loaded. */
  private pendingEditOnLoad: boolean = false;
  // ---- P2.1 import surface: the launcher shows when the sandbox holds no pack, and the import runs here ----
  @State showLauncher: boolean = false;     // the "no game yet" panel with the Add Game button
  @State importing: boolean = false;        // an import is running (the panel shows the progress)
  @State importFiles: number = 0;           // files written so far
  @State importPct: number = 0;             // 0..100, from the tar bytes consumed
  @State importNote: string = '';           // the current file, or the error after a failed import
  // ---- P2.1 step 4 / P2.2 skeleton: the installed-games library ----
  @State games: GameEntry[] = [];           // the games under files/games/, newest stamp first
  @State selectedTitle: string = '';        // the game the next start launches; '' = the first in the list
  private rootChosen: string = '';          // the directory startGame was last handed
  // ---- P3.1 frame-rate readout: a small corner badge over the game, polled twice a second ----
  // now: the second that just closed (moves every second); avg10: the 10-second mean, which is the number to
  // quote, because one bad second (a shader compile, a pool copy-back) fades out instead of tilting it.
  @State fpsNow: number = 0;                // frames in the last closed second
  @State fpsAvgMs: number = 0;             // that second's mean frame time (ms)
  @State fpsAvg10: number = 0;             // the 10-second mean rate
  @State fpsVisible: boolean = true;        // the badge; tapping it toggles it (on by default: the readout is the point)
  private fpsTimer: number = -1;           // the poll's id, cleared on disappear
  private dumpTimer: number = -1;          // pc-side "dump-frames" requests, checked once a second
  private keyProbeSeen: Set<string> = new Set<string>();   // P2.4: each key code logged once, for the gamepad probe

  /** The directory the game runs from: the selected title's folder, or the first installed one. */
  private activeRoot(filesDir: string): string {
    if (this.rootChosen.length) return this.rootChosen;
    const base: string = gamesDir(filesDir);
    let first: string = '';
    if (this.selectedTitle.length) {
      first = base + '/' + this.selectedTitle;
    } else {
      const list: GameEntry[] = this.games.length ? this.games : listGames(filesDir);
      if (list.length) first = list[0].root;
    }
    return first.length ? first : base + '/01007EF00011E000';
  }

  /**
   * Read and clear the title the library asked for.
   *
   * Clearing it matters: the guest runs once per process, so a stale value would make a later visit to this page
   * try to start a second guest, which startGame ignores anyway but which would also skip the self-test fallback.
   */
  private async takeLaunchTarget(): Promise<string> {
    try {
      const ctx = this.getUIContext().getHostContext();
      if (!ctx) return '';
      const p = await preferences.getPreferences(ctx, 'library');
      const v = p.getSync('launchTitle', '') as string;
      if (v.length > 0) {
        p.deleteSync('launchTitle');
        await p.flush();
        dmhost.log(`startOnce: the library asked for ${v}`);
      }
      // The settings page's "adjust layout" arrives the same way, and it must not start a game: the editor is
      // the whole point of that trip.
      const wantEdit = p.getSync('editPadOnLoad', false) as boolean;
      if (wantEdit === true) {
        p.deleteSync('editPadOnLoad');
        await p.flush();
        this.pendingEditOnLoad = true;
        dmhost.log('startOnce: the settings page asked for the pad editor');
      }
      return v;
    } catch (e) {
      return '';
    }
  }

  /** Re-read the library (after an import or a delete). */
  private refreshLibrary(filesDir: string): void {
    this.games = listGames(filesDir);
    dmhost.log(`library: ${this.games.length} game(s)`);
    for (const g of this.games) {
      dmhost.log(`  ${g.titleId} "${g.name}" ${humanSize(g.sizeBytes)} stamp ${g.stamp.substring(0, 12)}${g.hasData ? '' : ' (incomplete)'}`);
    }
    if (this.selectedTitle.length === 0 && this.games.length) this.selectedTitle = this.games[0].titleId;
  }

  /**
   * Show the library over a running game.
   *
   * The guest owns the native thread for the life of the process, so leaving the library cannot stop it: the
   * panel draws over the surface and Play resumes whichever entry is chosen next time the app starts. A user who
   * wants to switch games restarts the app (the library is what startOnce reads).
   */
  /**
   * Ask to leave the game and return to the library.
   *
   * The guest owns the native thread for the life of the process (dm_main runs nnMain, which never returns), so
   * the library cannot be reached by unwinding: the app ends itself and the next launch opens on the library.
   * The kernel reclaims the GPU context, the threads and the descriptors on the way out, which is why this is
   * safer than cancelling a detached thread inside the guest.
   */
  onBackPress(): boolean {
    if (this.editMode) {
      this.exitEditMode(true);
      return true;
    }
    if (this.cheatsSheetOpen) {
      this.cheatsSheetOpen = false;
      return true;
    }
    if (this.reportSheetOpen) {
      this.reportSheetOpen = false;
      return true;
    }
    if (this.quickMenuOpen) {
      this.quickMenuOpen = false;
      return true;
    }
    if (this.confirmExit) {
      this.confirmExit = false;
      return true;
    }
    if (this.isGame) {
      this.quickMenuOpen = true;
      return true;
    }
    return false;
  }

  private openLibrary(): void {
    if (this.isGame) {
      this.confirmExit = true;
      this.pushPad();
      dmhost.log('library: exit confirm shown');
      return;
    }
    // not running a game (the self-test scene): the library page owns the library
    dmhost.log('library: returning to the library page');
    router.replaceUrl({ url: 'pages/LibraryPage' }).catch((e: Error) => {
      dmhost.log(`library: return failed: ${e.message}`);
    });
  }

  /**
   * Leave the game: run the host's graceful exit, then end the process.
   *
   * Why the process ends at all: the guest owns its native thread for the life of the process (napi_bridge.c's
   * g_game_started is a one-shot latch, and main.c's nnMain never returns), so there is no "stop the guest and stay"
   * path in this host. The next launch starts on pages/LibraryPage (EntryAbility.ets:21 loads it unconditionally), so
   * ending the process *is* returning to the library — the user sees the game close and the library open again.
   *
   * dmhost.stopGame() runs hle_lifecycle.c's dm_host_shutdown: the save counter, recording and cheats state are
   * flushed, audio is suspended, and the graphics pipeline is drained and its archive written, all before _exit(0).
   * terminateSelf() below is the fallback for the case where that drain is stuck past its own deadline.
   */
  /** Graceful off-UI-thread teardown + restartApp directly back to LibraryPage (via ExitFlow). */
  private async exitToLibrary(): Promise<void> {
    if (this.exiting) return;
    this.exiting = true;
    this.confirmExit = false;
    this.quickMenuOpen = false;
    this.reportSheetOpen = false;
    this.cheatsSheetOpen = false;
    if (this.fpsTimer >= 0) { clearInterval(this.fpsTimer); this.fpsTimer = -1; }
    if (this.dumpTimer >= 0) { clearInterval(this.dumpTimer); this.dumpTimer = -1; }
    if (this.idleTimer >= 0) { clearTimeout(this.idleTimer); this.idleTimer = -1; }
    this.padButtons = 0;
    this.clearPhysicalPadState(false);
    this.lx = 0;
    this.ly = 0;
    this.rx = 0;
    this.ry = 0;
    dmhost.setPad(0, 0, 0, 0, 0);
    const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext | undefined;
    await runExitToLibrary(ctx, this.selectedTitle);
  }

  private activeTitleId(): string {
    if (this.rootChosen.length > 0) {
      const parts: string[] = this.rootChosen.split('/');
      const last: string = parts[parts.length - 1];
      if (/^[0-9A-Fa-f]{16}$/.test(last)) return last.toUpperCase();
    }
    return this.selectedTitle;
  }

  private activeGameName(): string {
    const tid: string = this.activeTitleId();
    const hit: GameEntry | undefined = this.games.find((g: GameEntry): boolean => g.titleId.toUpperCase() === tid.toUpperCase());
    return hit !== undefined ? displayName(hit) : tid;
  }

  private activeGameIconUri(): string {
    const tid: string = this.activeTitleId();
    const hit: GameEntry | undefined = this.games.find((g: GameEntry): boolean => g.titleId.toUpperCase() === tid.toUpperCase());
    if (hit !== undefined && hit.iconPath.length > 0) {
      return imageUriFor(hit.iconPath);
    }
    return '';
  }

  /** Launch one library entry. */
  private async launchGame(filesDir: string, cache: string, titleId: string): Promise<void> {
    if (this.isGame) return;   // the guest owns the native thread for the life of the process
    const root: string = gamesDir(filesDir) + '/' + titleId;
    this.selectedTitle = titleId;
    this.rootChosen = root;
    this.showLauncher = false;
    this.isGame = true;
    this.requestPadFocus();
    this.status = 'dm: game';
    dmhost.log(`launch: ${titleId} from ${root}`);
    this.loadPadConfig(root);
    this.applySavedOpMode();
    markGameLaunched(root);
    this.applySysLang(root);
    dmhost.startGame(root, filesDir + '/save', cache);
  }

  /** Delete one library entry (its data only; saves live apart). */
  private removeGame(filesDir: string, titleId: string): void {
    const ok: boolean = deleteGame(filesDir, titleId);
    dmhost.log(`library: delete ${titleId} -> ${ok}`);
    if (titleId === this.selectedTitle) this.selectedTitle = '';
    this.refreshLibrary(filesDir);
  }
  private editZone: PadZone | null = null; // the zone a finger is dragging in edit mode
  private longPressTimer: number = -1;    // a press-and-hold on a zone in play mode enters edit mode
  private prefs: preferences.Preferences | null = null;   // per-game pad layout store
  private static readonly PREF_ZONES = 'zones';
  private static readonly PREF_OPACITY = 'opacity';
  private static readonly PREF_SCALE = 'scale';
  private static readonly PREF_DEADZONE = 'deadzone';
  private static readonly PREF_HAPTICS = 'haptics';
  private static readonly PREF_FLOATING_STICK = 'floatingStick';

  // The default zones as packed (the literal above); restoring the default layout in edit mode starts from here.
  // ArkTS strict mode has no object spread: copy the fields explicitly into a new PadZone each.
  private readonly defaultZones: PadZone[] = this.zones.map((z: PadZone): PadZone =>
    ({ role: z.role, cx: z.cx, cy: z.cy, r: z.r, bit: z.bit, label: z.label }));

  // Load the game's default pad layout from the pack's profile.tsv and the user's saved layout on top.
  private async loadPadConfig(root: string): Promise<void> {
    const ctx = this.getUIContext().getHostContext();
    let titleId: string = 'default';
    // root is games/<titleId> itself: the title is its last segment, not a subdirectory of it
    const base: string = root.substring(root.lastIndexOf('/') + 1);
    if (/^[0-9A-F]{16}$/.test(base)) titleId = base;
    try {
      // the game's default: the pack's profile.tsv, the same rows the host reads for the game's constants. Nothing
      // game-specific is baked into the HAP, so one build starts every game with its own layout.
      // pad_layout: 0 simple, 1 full, 2 touch (game.py's profile rows)
      const rows: string[] = fs.readTextSync(root + '/profile.tsv').split('\n');
      for (const row of rows) {
        const f: string[] = row.split('\t');
        if (f.length >= 2 && f[0] === 'pad_layout') {
          const n: number = parseInt(f[1]);
          if (n === 0) this.padLayout = 'simple';
          else if (n === 1) this.padLayout = 'full';
          else if (n === 2) this.padLayout = 'touch';
          break;
        }
      }
    } catch (e) {
      // no profile.tsv (an older pack): keep the compiled-in default ('full')
    }
    try {
      if (ctx) {
        // preferences: the per-game store; the file lives in the app's preferences dir
        this.prefs = await preferences.getPreferences(ctx, 'pad_' + titleId);
        const saved = this.prefs.getSync(Index.PREF_ZONES, '') as string;
        if (saved.length) {
          const zs: object[] = JSON.parse(saved) as object[];
          // adopt by role: the saved set wins for every role it names, sizes and all
          for (const o of zs) {
            const s = o as Record<string, Object>;
            const role = s['role'] as number;
            const hit = this.zones.find((q: PadZone): boolean => q.role === role);
            if (hit !== undefined) {
              const cx: number = s['cx'] as number;
              const cy: number = s['cy'] as number;
              const r: number = s['r'] as number;
              // Migrate untouched legacy shoulder defaults so ZL/ZR never collide with the corner HUD pills.
              const isLegacyZLZR: boolean = (role === PadRole.ZL || role === PadRole.ZR) &&
                Math.abs(cy - 0.13) < 0.001 && Math.abs(r - 0.032) < 0.001;
              const isLegacyLR: boolean = (role === PadRole.L || role === PadRole.R) &&
                Math.abs(cy - 0.25) < 0.001 && Math.abs(r - 0.030) < 0.001;
              hit.cx = cx;
              hit.cy = isLegacyZLZR ? 0.156 : (isLegacyLR ? 0.264 : cy);
              hit.r = isLegacyZLZR ? 0.029 : (isLegacyLR ? 0.028 : r);
            }
          }
        }
        const op: preferences.ValueType = this.prefs.getSync(Index.PREF_OPACITY, 1.0);
        const sc: preferences.ValueType = this.prefs.getSync(Index.PREF_SCALE, 1.0);
        const dz: preferences.ValueType = this.prefs.getSync(Index.PREF_DEADZONE, 0.06);
        const hp: preferences.ValueType = this.prefs.getSync(Index.PREF_HAPTICS, true);
        const fsStick: preferences.ValueType = this.prefs.getSync(Index.PREF_FLOATING_STICK, false);
        if (typeof op === 'number' && op > 0) this.padOpacity = op;
        if (typeof sc === 'number' && sc > 0) this.padScale = sc;
        if (typeof dz === 'number' && dz >= 0.02 && dz <= 0.25) this.stickDeadzone = dz;
        if (typeof hp === 'boolean') this.hapticsEnabled = hp;
        if (typeof fsStick === 'boolean') this.floatingStick = fsStick;
      }
    } catch (e) {
      // preferences unavailable: the compiled defaults stand, edits just do not survive
    }
    this.drawPad();
  }

  private savePadConfig(): void {
    if (!this.prefs) return;
    try {
      // ArkTS strict: no untyped object literals - a declared shape for the serialized zone
      const saved: SavedZone[] = this.zones.map((z: PadZone): SavedZone =>
        ({ role: z.role, cx: z.cx, cy: z.cy, r: z.r }));
      this.prefs.putSync(Index.PREF_ZONES, JSON.stringify(saved));
      this.prefs.putSync(Index.PREF_OPACITY, this.padOpacity);
      this.prefs.putSync(Index.PREF_SCALE, this.padScale);
      this.prefs.putSync(Index.PREF_DEADZONE, this.stickDeadzone);
      this.prefs.putSync(Index.PREF_HAPTICS, this.hapticsEnabled);
      this.prefs.putSync(Index.PREF_FLOATING_STICK, this.floatingStick);
      this.prefs.flush();
      dmhost.log(`pad layout saved (${this.zones.length} zones, x${this.padScale.toFixed(2)}, ${(this.padOpacity * 100) | 0}%)`);
    } catch (e) {
      dmhost.log(`pad layout save failed: ${e}`);
    }
  }
  // Keyboard ->gamepad. Buttons are ORed into padButtons; Enter and space map to A (confirm), Backspace to B (cancel), Esc to Plus (pause),
  // the DPAD and WASD both to the DPAD, and Shift/Control to ZL/ZR.
  private readonly keyMap: Map<number, number> = new Map([
    [2039, DM_BTN_UP], [2035, DM_BTN_DOWN], [2017, DM_BTN_LEFT], [2020, DM_BTN_RIGHT],   // W S A D
    [2012, DM_BTN_UP], [2013, DM_BTN_DOWN], [2014, DM_BTN_LEFT], [2015, DM_BTN_RIGHT],   // DPAD arrows
    [2054, DM_BTN_A], [2052, DM_BTN_A],                                                    // Enter, Space
    [2053, DM_BTN_B],                                                                     // Backspace
    [2047, DM_BTN_ZL], [2048, DM_BTN_ZR],                                                 // Left/Right Shift
    [1, DM_BTN_PLUS],                                                                     // Esc
  ]);

  /** Height-bounded pixel radius matching both hitZone() and drawPad() 1:1 on 20:9 displays. */
  private zoneRadiusPx(r: number, w: number, h: number): number {
    return Math.min(r * w, r * 2.15 * h) * this.padScale;
  }

  private stickRadiusPx(r: number, w: number, h: number): number {
    return Math.min(r * w, r * 2.15 * h);
  }

  private isPillRole(role: PadRole): boolean {
    return role === PadRole.ZL || role === PadRole.ZR || role === PadRole.L || role === PadRole.R ||
      role === PadRole.Plus || role === PadRole.Minus;
  }

  private isDpadRole(role: PadRole): boolean {
    return role === PadRole.Up || role === PadRole.Down || role === PadRole.Left || role === PadRole.Right;
  }

  private isFaceRole(role: PadRole): boolean {
    return role === PadRole.A || role === PadRole.B || role === PadRole.X || role === PadRole.Y;
  }

  private effectiveOpacity(): number {
    if (this.editMode) return Math.max(0.85, this.padOpacity);
    let op: number = this.padOpacity;
    if (this.physicalPadDim) {
      if (this.ctrlCfg.autoHideVirtualPad === 'hide') return 0;
      if (this.ctrlCfg.autoHideVirtualPad === 'dim') op *= 0.16;
    } else if (this.idleDim) {
      op *= 0.62;
    }
    return Math.max(0.08, Math.min(1.0, op));
  }

  private bumpTouchActivity(): void {
    let redraw: boolean = false;
    if (this.physicalPadDim) { this.physicalPadDim = false; redraw = true; }
    if (this.idleDim) { this.idleDim = false; redraw = true; }
    if (this.idleTimer >= 0) { clearTimeout(this.idleTimer); this.idleTimer = -1; }
    this.idleTimer = setTimeout(() => {
      this.idleTimer = -1;
      if (this.fingerZones.size === 0 && !this.editMode && this.isGame) {
        this.idleDim = true;
        this.drawPad();
      }
    }, 4000);
    if (redraw) this.drawPad();
  }

  private triggerHaptic(): void {
    if (!this.hapticsEnabled) return;
    try {
      vibrator.startVibration({ type: 'preset', effectId: 'haptic.effect.soft', count: 1 }, { usage: 'touch' })
        .catch(() => {});
    } catch (e) {
      // device or permission unavailable: silent no-op
    }
  }

  // Height-bounded pixel hit test matching drawPad() 1:1 (including contoured pill shoulders).
  private hitZone(x: number, y: number, w: number, h: number): PadZone | null {
    const px: number = x * w;
    const py: number = y * h;
    for (const z of this.zones) {
      const zcx: number = z.cx * w;
      const zcy: number = z.cy * h;
      const pr: number = this.zoneRadiusPx(z.r, w, h);
      if (this.isPillRole(z.role)) {
        const hw: number = pr * 1.25;
        const hh: number = pr * 0.72;
        if (Math.abs(px - zcx) <= hw && Math.abs(py - zcy) <= hh) return z;
      } else {
        const dx: number = px - zcx;
        const dy: number = py - zcy;
        if (dx * dx + dy * dy <= pr * pr * 1.12) return z;
      }
    }
    return null;
  }

  private inStick(x: number, y: number, cx: number, cy: number, r: number, w: number, h: number): boolean {
    const dx: number = x * w - cx * w;
    const dy: number = y * h - cy * h;
    const pr: number = this.stickRadiusPx(r, w, h);
    return dx * dx + dy * dy <= pr * pr;
  }

  private handleTouch(event: TouchEvent): void {
    if (this.quickMenuOpen || this.confirmExit || this.reportSheetOpen || this.exiting) return;
    this.bumpTouchActivity();
    const ty: number = event.type;
    const aw: number = event.target.area.width as number;
    const ah: number = event.target.area.height as number;
    const w: number = aw > 0 ? aw : this.overlayW;
    const h: number = ah > 0 ? ah : this.overlayH;
    const changed: TouchObject[] = event.changedTouches ?? [];
    const all: TouchObject[] = event.touches ?? [];

    // ---- edit mode: Canvas is beneath PadEditBar so ArkUI naturally routes toolbar taps ----
    if (this.editMode) {
      if (ty === TouchType.Down) {
        for (const t of changed) {
          const x: number = t.x / w;
          const y: number = t.y / h;
          const zone = this.hitZone(x, y, w, h);
          if (zone) {
            if (this.editZone === zone && this.editPinch === -1 && t.id !== this.editDragFinger) {
              this.editPinch = t.id;
              this.editPinchStart = this.editDist(t, all, w, h) / Math.max(zone.r, 0.001);
            } else if (!this.editZone) {
              this.editZone = zone;
              this.activeEditLabel = zone.label;
              this.editDragFinger = t.id;
              this.drawPad();
            }
          }
        }
      } else if (ty === TouchType.Move) {
        if (this.editZone) {
          for (const t of all) {
            if (t.id === this.editDragFinger) {
              let nx: number = Math.min(0.98, Math.max(0.02, t.x / w));
              let ny: number = Math.min(0.96, Math.max(0.06, t.y / h));
              // Gentle snap to horizontal/vertical centerlines
              if (Math.abs(nx - 0.5) < 0.012) nx = 0.5;
              if (Math.abs(ny - 0.5) < 0.016) ny = 0.5;
              this.editZone.cx = nx;
              this.editZone.cy = ny;
            } else if (t.id === this.editPinch) {
              const d: number = this.editDist(t, all, w, h);
              const nr: number = Math.min(0.12, Math.max(0.018, d / Math.max(this.editPinchStart, 0.001)));
              this.editZone.r = nr;
            }
          }
          this.drawPad();
        }
      } else if (ty === TouchType.Up || ty === TouchType.Cancel) {
        for (const t of changed) {
          if (t.id === this.editDragFinger) {
            this.editZone = null;
            this.activeEditLabel = '';
            this.editDragFinger = -1;
            this.drawPad();
          }
          if (t.id === this.editPinch) this.editPinch = -1;
        }
      }
      return;
    }

    // ---- play mode ----
    if (ty === TouchType.Down) {
      for (const t of changed) {
        const x: number = t.x / w;
        const y: number = t.y / h;
        if (this.isGame && this.longPressTimer === -1 && t.x < 70 && t.y < 70) {
          this.longPressTimer = setTimeout(() => {
            this.longPressTimer = -1;
            this.padButtons = 0;
            this.pushPad();
            this.openLibrary();
          }, 1200);
        }
        const zone = this.hitZone(x, y, w, h);
        if (zone) {
          const wasDown: boolean = (this.padButtons & zone.bit) !== 0;
          this.fingerZones.set(t.id, zone.role);
          this.fingerButtons.set(t.id, zone.bit);
          this.padButtons |= zone.bit;
          if (!wasDown) this.triggerHaptic();
          if (this.longPressTimer === -1 && this.isGame) {
            const zRole: PadRole = zone.role;
            this.longPressTimer = setTimeout(() => {
              this.longPressTimer = -1;
              if (this.fingerZones.size === 1 && this.fingerZones.get(t.id) === zRole) {
                for (const r of this.fingerZones.keys()) { this.fingerZones.delete(r); this.fingerButtons.delete(r); }
                this.padButtons = 0;
                this.pushPad();
                this.editMode = true;
                this.editZone = null;
                this.activeEditLabel = '';
                this.editDragFinger = -1;
                this.editPinch = -1;
                dmhost.log('pad layout editor on');
              }
            }, Index.LONG_PRESS_MS);
          }
        } else if (this.inStick(x, y, LS_CX, LS_CY, LS_R, w, h) ||
          (this.floatingStick && x < 0.42 && y > 0.30 && this.lsOwner === -1)) {
          this.lsOwner = t.id;
          this.lsOriginX = this.floatingStick ? x : LS_CX;
          this.lsOriginY = this.floatingStick ? y : LS_CY;
          this.fingerZones.set(t.id, PadRole.LS);
          this.updateStickFromFinger(t);
        } else if (this.inStick(x, y, RS_CX, RS_CY, RS_R, w, h) ||
          (this.floatingStick && x > 0.58 && y > 0.38 && this.rsOwner === -1)) {
          this.rsOwner = t.id;
          this.rsOriginX = this.floatingStick ? x : RS_CX;
          this.rsOriginY = this.floatingStick ? y : RS_CY;
          this.fingerZones.set(t.id, PadRole.RS);
          this.updateStickFromFinger(t);
        }
      }
    } else if (ty === TouchType.Move) {
      if (this.longPressTimer !== -1) { clearTimeout(this.longPressTimer); this.longPressTimer = -1; }
      for (const t of all) {
        if (t.id === this.lsOwner) this.updateStickFromFinger(t);
        if (t.id === this.rsOwner) this.updateStickFromFinger(t);
      }
    } else if (ty === TouchType.Up || ty === TouchType.Cancel) {
      if (this.longPressTimer !== -1) { clearTimeout(this.longPressTimer); this.longPressTimer = -1; }
      for (const t of changed) {
        const role: PadRole | undefined = this.fingerZones.get(t.id);
        this.fingerZones.delete(t.id);
        this.fingerButtons.delete(t.id);
        if (role === PadRole.LS || role === PadRole.RS) {
          if (t.id === this.lsOwner) {
            this.lsOwner = -1;
            this.lsOriginX = LS_CX;
            this.lsOriginY = LS_CY;
            this.lx = 0;
            this.ly = 0;
          }
          if (t.id === this.rsOwner) {
            this.rsOwner = -1;
            this.rsOriginX = RS_CX;
            this.rsOriginY = RS_CY;
            this.rx = 0;
            this.ry = 0;
          }
        } else {
          this.padButtons = 0;
          for (const bit of this.fingerButtons.values()) this.padButtons |= bit;
        }
      }
    }
    this.pushPad();
  }

  // Edit-mode helpers: the distance between the two editing fingers in normalized units, and the long-press budget.
  private editDragFinger: number = -1;
  private editPinch: number = -1;
  private editPinchStart: number = 1.0;
  private static readonly LONG_PRESS_MS: number = 800;

  private editDist(t: TouchObject, all: TouchObject[], w: number, h: number): number {
    for (const o of all) {
      if (o.id === this.editDragFinger) {
        const dx: number = (t.x - o.x) / w;
        const dy: number = (t.y - o.y) / h;
        return Math.sqrt(dx * dx + dy * dy * this.aspect * this.aspect) / Math.max(this.aspect, 0.001);
      }
    }
    return 0;
  }

  /**
   * Both axes of one stick, from the finger's offset from its centre.
   *
   * The first version returned a single number that used only nx in its result (ny went into the magnitude and
   * was then discarded), and the caller assigned that same number to x and to y - so the stick could only move
   * along one diagonal. This returns the two components separately, with the vector clamped to the unit circle so
   * a finger outside the ring does not exceed full deflection.
   */
  private stickAxes(x: number, y: number, cx: number, cy: number, r: number, w: number, h: number): number[] {
    const px: number = cx * w;
    const py: number = cy * h;
    const pr: number = this.stickRadiusPx(r, w, h);
    const nx: number = (x - px) / pr;
    const ny: number = (y - py) / pr;
    const n: number = Math.sqrt(nx * nx + ny * ny);
    if (n < this.stickDeadzone) return [0, 0];
    const scaled: number = Math.min(1.0, (n - this.stickDeadzone) / Math.max(0.1, 1.0 - this.stickDeadzone));
    const k: number = (scaled / n) * DM_STICK_MAX;
    return [Math.round(nx * k), Math.round(ny * k)];
  }

  private updateStickFromFinger(t: TouchObject): void {
    if (t.id === this.lsOwner) {
      const a: number[] = this.stickAxes(t.x, t.y, this.lsOriginX, this.lsOriginY, LS_R, this.overlayW, this.overlayH);
      this.lx = a[0];
      this.ly = -a[1];
    } else if (t.id === this.rsOwner) {
      const a: number[] = this.stickAxes(t.x, t.y, this.rsOriginX, this.rsOriginY, RS_R, this.overlayW, this.overlayH);
      this.rx = a[0];
      this.ry = -a[1];
    }
  }

  /**
   * Hand the pad state to the guest, and repaint.
   *
   * The repaint belongs here: a press is exactly the moment the guide has to change, and every path that changes
   * a button or a stick already funnels through this call (measured before: padButtons updated but nothing
   * redrew, so a press looked identical to no press).
   */
  private clearPhysicalPadState(push: boolean): void {
    this.keyBits = 0;
    for (let s = 0; s < this.physSlots.length; s++) {
      const st: PhysSlotState = this.physSlots[s];
      st.buttons = 0;
      st.hatBits = 0;
      st.trigBits = 0;
      st.lx = 0;
      st.ly = 0;
      st.rx = 0;
      st.ry = 0;
      if (push) dmhost.setPadPlayer(s, 0, 0, 0, 0, 0);
    }
    if (push) this.pushPad();
  }

  private pushPhysSlot(slot: number): void {
    if (slot < 0 || slot >= this.physSlots.length) return;
    const st: PhysSlotState = this.physSlots[slot];
    const btns: number = st.buttons | st.hatBits | st.trigBits;
    dmhost.setPadPlayer(slot, btns, st.lx, st.ly, st.rx, st.ry);
    if (slot === 0) this.drawPad();
  }

  private pushPad(): void {
    const buttons: number = this.padButtons | this.keyBits;
    dmhost.setPad(buttons, this.lx, this.ly, this.rx, this.ry);
    this.drawPad();
  }

  private resolveSlotForDevice(deviceId: number): number {
    const mapped: number | undefined = this.deviceSlotMap.get(deviceId);
    if (mapped !== undefined) return mapped; // 0..3 or -1 (explicitly disabled)
    return 0; // fallback to P1 for unassigned/synthetic gamepads
  }

  private async refreshControllerState(): Promise<void> {
    try {
      const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
      if (!ctx) return;
      const loaded: ControllerConfig = await loadControllerConfig(ctx);
      this.ctrlCfg = loaded;
      this.ctrlFaceLayout = loaded.faceLayout;
      this.ctrlAutoHidePad = loaded.autoHideVirtualPad;
      const devs = await listManagedDevices(loaded);
      this.deviceSlotMap = buildDeviceSlotMap(devs);
      this.connectedPads = countGamepads(devs, true);
      const mask: number = computePlayersMask(devs);
      if (this.isGame) dmhost.setPadPlayers(mask);
      dmhost.log(`controllers: ${this.connectedPads} active pad(s), mask=0x${mask.toString(16)}, layout=${loaded.faceLayout}`);
    } catch (_e) {
      // keep defaults
    }
  }

  private updateControllerQuickPref(faceLayout?: FaceLayoutMode, autoHide?: AutoHidePadMode): void {
    const next: ControllerConfig = cloneControllerConfig(this.ctrlCfg);
    if (faceLayout !== undefined) next.faceLayout = faceLayout;
    if (autoHide !== undefined) next.autoHideVirtualPad = autoHide;
    this.ctrlCfg = next;
    this.ctrlFaceLayout = next.faceLayout;
    this.ctrlAutoHidePad = next.autoHideVirtualPad;
    if (next.autoHideVirtualPad === 'keep') this.physicalPadDim = false;
    this.drawPad();
    const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
    if (ctx) saveControllerConfig(ctx, next);
  }

  // ---- P3.1 frame-rate readout -----------------------------------------------------------------------------------
  // The badge polls dmhost.getFps() twice a second; the native side closes a one-second window per call, so twice a
  // second catches each window before the next overwrites it, and a 500 ms poll cannot pile up on the UI thread.
  // The badge shows two numbers side by side:
  //   the live one (the second that just closed) - moves every second, shows spikes a mean would hide
  //   the 10 s mean - the number to quote; a shader compile or a pool copy-back fades out over ten seconds
  private fpsPoll(): void {
    const r: Record<string, number> = dmhost.getFps() as Record<string, number>;
    this.fpsNow = Math.round(r['now']);
    this.fpsAvgMs = Math.round(r['avgMs'] * 10) / 10;
    this.fpsAvg10 = Math.round(r['avg10']);
  }

  private fpsToggle(): void {
    this.fpsVisible = !this.fpsVisible;
    if (this.fpsVisible) {
      this.fpsPoll();
      this.fpsTimer = setInterval(() => this.fpsPoll(), 500);
    } else {
      if (this.fpsTimer >= 0) { clearInterval(this.fpsTimer); this.fpsTimer = -1; }
    }
  }

  private applyGameAudio(): void {
    dmhost.setAudioVolume(this.audioVolume);
    dmhost.setAudioMuted(this.audioMuted);
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return;
    preferences.getPreferences(ctx, 'library').then((lib: preferences.Preferences) => {
      lib.putSync('audioVolume', this.audioVolume);
      lib.putSync('audioMuted', this.audioMuted);
      lib.flush();
    }).catch(() => {});
  }

  private applySavedOpMode(): void {
    let mode: string = 'auto';
    try {
      const ctx = this.getUIContext().getHostContext();
      if (ctx) {
        const lib = preferences.getPreferencesSync(ctx, { name: 'library' });
        const om = lib.getSync('opMode', 'auto') as string;
        if (typeof om === 'string' && (om === 'handheld' || om === 'docked' || om === 'auto')) {
          mode = om;
        }
      }
    } catch (_e) {
      // default to profile opmode
    }
    dmhost.setOpMode(mode === 'handheld' ? 0 : mode === 'docked' ? 1 : -1);
  }

  /**
   * 系统语言: keep this game's env.txt DM_LANG in step with 设置 → 系统语言 right before the host starts.
   * Done on the launch path (not only on the settings page) so a pack installed or imported under an older
   * setting picks the current language up on its first start.
   */
  private applySysLang(root: string): void {
    try {
      const ctx = this.getUIContext().getHostContext();
      if (!ctx) return;
      const lang: string = readSysLangSync(ctx);
      const ok: boolean = applySysLangToGame(root, lang);
      dmhost.log(`lang: ${lang} -> ${root}/env.txt ${ok ? 'ok' : 'failed'}`);
    } catch (e) {
      // a failed write must not block the launch
    }
  }

  private loadAppAudioPrefs(): void {
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return;
    preferences.getPreferences(ctx, 'library').then((lib: preferences.Preferences) => {
      const av = lib.getSync('audioVolume', 100) as number;
      const am = lib.getSync('audioMuted', false) as boolean;
      const fv = lib.getSync('fpsVisible', true) as boolean;
      const ar = lib.getSync('aspectMode', 'stretch') as string;
      if (typeof av === 'number') this.audioVolume = Math.max(0, Math.min(100, av));
      if (typeof am === 'boolean') this.audioMuted = am;
      if (typeof fv === 'boolean') {
        this.fpsVisible = fv;
        this.hudMode = fv ? 1 : 0;
      }
      if (typeof ar === 'string' && (ar === 'stretch' || ar === '16:9' || ar === '4:3' || ar === '21:9')) {
        this.aspectMode = ar;
        this.updateSurfaceBounds();
      }
      dmhost.setAudioVolume(this.audioVolume);
      dmhost.setAudioMuted(this.audioMuted);
    }).catch(() => {});
  }

  private updateSurfaceBounds(): void {
    if (this.aspectMode === 'stretch' || this.overlayW <= 0 || this.overlayH <= 0) {
      this.surfaceW = '100%';
      this.surfaceH = '100%';
      return;
    }
    let ratio: number = 16 / 9;
    if (this.aspectMode === '4:3') ratio = 4 / 3;
    else if (this.aspectMode === '21:9') ratio = 21 / 9;
    const screenRatio: number = this.overlayW / this.overlayH;
    if (screenRatio > ratio) {
      this.surfaceH = this.overlayH;
      this.surfaceW = Math.round(this.overlayH * ratio);
    } else {
      this.surfaceW = this.overlayW;
      this.surfaceH = Math.round(this.overlayW / ratio);
    }
  }

  private setAspectMode(mode: string): void {
    this.aspectMode = mode;
    this.updateSurfaceBounds();
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return;
    preferences.getPreferences(ctx, 'library').then((lib: preferences.Preferences) => {
      lib.putSync('aspectMode', mode);
      lib.flush();
    }).catch(() => {});
  }

  private requestPadFocus(): void {
    try {
      this.getUIContext().getFocusController().requestFocus('dm_pad_root');
    } catch (e) {}
  }

  aboutToAppear(): void {
    this.loadAppAudioPrefs();
    this.refreshControllerState();
    this.dumpTimer = setInterval(() => this.pollFrameRequest(), 1000);
    this.kbdTimer = setInterval(() => this.pollTextInput(), 200);
    try {
      this.padDeviceChangeCb = (ev: inputDevice.DeviceListener) => {
        if (ev.type === 'remove') {
          this.clearPhysicalPadState(true);
          this.physicalPadDim = false;
          this.drawPad();
        }
        this.refreshControllerState();
        dmhost.log(`input device ${ev.type}: id=${ev.deviceId}`);
      };
      inputDevice.on('change', this.padDeviceChangeCb);
    } catch (e) {
      dmhost.log(`inputDevice listener unavailable: ${e}`);
    }
  }

  aboutToDisappear(): void {
    if (this.fpsTimer >= 0) { clearInterval(this.fpsTimer); this.fpsTimer = -1; }
    if (this.dumpTimer >= 0) { clearInterval(this.dumpTimer); this.dumpTimer = -1; }
    if (this.kbdTimer >= 0) { clearInterval(this.kbdTimer); this.kbdTimer = -1; }
    if (this.kbdVisible) {
      this.kbdVisible = false;
      try { dmhost.submitTextInput(false, ''); } catch (e) {}
    }
    if (this.idleTimer >= 0) { clearTimeout(this.idleTimer); this.idleTimer = -1; }
    if (this.padDeviceChangeCb !== undefined) {
      try { inputDevice.off('change', this.padDeviceChangeCb); } catch (e) {}
      this.padDeviceChangeCb = undefined;
    }
  }

  /**
   * `aa start --ps nx2a.cmd dump-frames` cannot call the native module from EntryAbility with any
   * certainty that it is the same instance the running game uses, so EntryAbility leaves a request
   * file and this page - the one that owns the live game - does the export. The export itself is a
   * worker thread; frames.json in the request's folder marks completion for the PC side.
   */
  private pollTextInput(): void {
    if (this.kbdVisible) return;
    try {
      const req = dmhost.pollTextInput() as Record<string, Object> | undefined;
      if (!req) return;
      this.kbdTitle = (req['title'] as string) || '输入文字';
      this.kbdSub = (req['sub'] as string) || '';
      this.kbdGuide = (req['guide'] as string) || '';
      this.kbdText = (req['initial'] as string) || '';
      this.kbdMinChars = (req['minChars'] as number) || 0;
      this.kbdMaxChars = (req['maxChars'] as number) || 0;
      this.kbdVisible = true;
    } catch (e) {}
  }

  private submitTextInput(accepted: boolean): void {
    if (!this.kbdVisible) return;
    if (accepted && this.kbdMinChars > 0 && this.kbdText.length < this.kbdMinChars) return;
    this.kbdVisible = false;
    try {
      dmhost.submitTextInput(accepted, this.kbdText);
    } catch (e) {}
    this.requestPadFocus();
  }

  private pollFrameRequest(): void {
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    const titleId: string = this.selectedTitle;
    if (files.length === 0 || !/^[0-9A-Fa-f]{16}$/.test(titleId)) return;
    const req: string = `${files}/games/${titleId}/frames-request.json`;
    try { if (!fs.accessSync(req)) return; } catch (e) { return; }
    try {
      const r: Record<string, string> = JSON.parse(fs.readTextSync(req)) as Record<string, string>;
      const dir: string = r['dir'] ?? '';
      try { fs.unlinkSync(req); } catch (e) { /* already gone */ }
      if (dir.length === 0) return;
      try { fs.mkdirSync(dir); } catch (e) { /* exists */ }
      const started: boolean = dmhost.dumpFrames(dir) as boolean;
      dmhost.log(`frames: dump ${started ? 'started' : 'refused'} -> ${dir}`);
    } catch (e) {
      try { fs.unlinkSync(req); } catch (e2) { /* ignore */ }
    }
  }

  /** The recorder's current state; false when this build has no recorder (DM_REC= in env.txt). */
  private recState(): boolean {
    try {
      return dmhost.recording() as boolean;
    } catch (e) {
      return false;
    }
  }

  /** Start/stop the input timeline from the quick menu. Stopping truncates it at this frame. */
  private toggleRecording(): void {
    try {
      this.recording = dmhost.recording(!this.recording) as boolean;
    } catch (e) {
      this.recording = false;
    }
    promptAction.showToast({
      message: this.recording ? '已开始录制输入' : '已停止录制，时间线截断在此',
      duration: 2500,
    });
  }

  /**
   * In-game problem report: copy what a support bundle needs into a folder the PC can read.
   *
   * The save is the one thing only the app can read (files/save is 0700 and SELinux keeps the shell
   * out), so it is packed here, in the same .nxsave the export picker writes. state.json is written
   * last: its presence is what tells the PC side the folder is complete, never a half-written one.
   */
  private reportProblem(): void {
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    const titleId: string = this.selectedTitle;
    if (files.length === 0 || !/^[0-9A-Fa-f]{16}$/.test(titleId)) {
      promptAction.showToast({ message: '当前没有运行中的游戏，无法生成上报包', duration: 3000 });
      return;
    }
    const gameDir: string = `${files}/games/${titleId}`;
    const dir: string = `${gameDir}/reports/${Date.now()}`;
    try {
      try { fs.mkdirSync(`${gameDir}/reports`); } catch (e) { /* exists */ }
      fs.mkdirSync(dir);
      // The input timeline is written every 250 ms; flush the open state first so the report's
      // input.keys covers everything up to this tap.
      try { dmhost.flushInput(); } catch (e) { /* an older library has no recorder */ }
      // The frame the packed save is taken at: a replay restores this save and lines the recorded
      // input up with it, instead of replaying the whole launch's timeline from the restored state.
      let frame: number = 0;
      try { frame = dmhost.frameNumber() as number; } catch (e) { frame = 0; }
      const n: number = packSave(saveDir(files, titleId), `${dir}/save.nxsave`, titleId,
                                 (_p: SaveProgress) => {});
      for (const name of ['crash.txt', 'env.txt', 'nx2a-data.json', 'profile.tsv', 'log.txt', 'input.keys']) {
        try { fs.copyFileSync(`${gameDir}/${name}`, `${dir}/${name}`); } catch (e) { /* absent */ }
      }
      // The run's own history, not just the frame on screen now: the host exports its 1 fps timeline
      // and the last 20 s at 10 fps into dir/frames. It runs on a worker thread; frames.json marks it
      // complete, and pull waits for it. A library without capture returns false and the report stands.
      const framesDir: string = `${dir}/frames`;
      try { fs.mkdirSync(framesDir); } catch (e) { /* exists */ }
      try { dmhost.dumpFrames(framesDir); } catch (e) { /* older library: no capture */ }
      let fps: string = '';
      try { fps = JSON.stringify(dmhost.getFps()); } catch (e) { fps = ''; }
      const state: ReportState = {
        title: titleId, when: Date.now(), saveFiles: n, fps: fps, frame: frame,
        note: 'created in game; the PC adds its note when it pulls the folder',
      };
      const f = fs.openSync(`${dir}/state.json`,
                            fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
      try { fs.writeSync(f.fd, JSON.stringify(state)); } finally { fs.closeSync(f); }
      promptAction.showToast({ message: `已生成上报包（${n} 个存档文件），连接电脑后用 nxreport pull 收集`, duration: 4000 });
      dmhost.log(`report: ${dir} (${n} save files)`);
    } catch (e) {
      promptAction.showToast({ message: `上报失败：${e instanceof Error ? e.message : JSON.stringify(e)}`, duration: 4000 });
      dmhost.log(`report failed: ${e instanceof Error ? e.message : JSON.stringify(e)}`);
    }
  }

  /** Rounded capsule path for contoured shoulder bumpers & system pills (API 12-safe). */
  private pathPill(c: CanvasRenderingContext2D, cx: number, cy: number, hw: number, hh: number): void {
    const r: number = Math.min(hh, hw);
    const x0: number = cx - hw;
    const y0: number = cy - hh;
    const x1: number = cx + hw;
    const y1: number = cy + hh;
    c.beginPath();
    c.moveTo(x0 + r, y0);
    c.lineTo(x1 - r, y0);
    c.arcTo(x1, y0, x1, y0 + r, r);
    c.lineTo(x1, y1 - r);
    c.arcTo(x1, y1, x1 - r, y1, r);
    c.lineTo(x0 + r, y1);
    c.arcTo(x0, y1, x0, y1 - r, r);
    c.lineTo(x0, y0 + r);
    c.arcTo(x0, y0, x0 + r, y0, r);
    c.closePath();
  }

  /** Crisp vector chevron for D-pad directions (never triggers system color emoji substitution). */
  private drawChevron(c: CanvasRenderingContext2D, role: PadRole, cx: number, cy: number, sz: number, fill: string): void {
    c.save();
    c.translate(cx, cy);
    if (role === PadRole.Right) c.rotate(Math.PI / 2);
    else if (role === PadRole.Down) c.rotate(Math.PI);
    else if (role === PadRole.Left) c.rotate(-Math.PI / 2);
    c.beginPath();
    c.moveTo(0, -sz * 0.62);
    c.lineTo(sz * 0.58, sz * 0.44);
    c.lineTo(0, sz * 0.20);
    c.lineTo(-sz * 0.58, sz * 0.44);
    c.closePath();
    c.fillStyle = fill;
    c.fill();
    c.restore();
  }

  /** Universal-contrast Dual-Rim Frosted Glass gamepad renderer (legible on white AND black frames). */
  private drawPad(): void {
    const w: number = this.overlayW;
    const h: number = this.overlayH;
    if (w <= 0 || h <= 0) return;
    const c: CanvasRenderingContext2D = this.ctx;
    c.clearRect(0, 0, w, h);
    if (!this.padVisible && !this.editMode) return;
    const op: number = this.effectiveOpacity();
    if (op <= 0) return;

    // Edit-mode symmetry guides
    if (this.editMode) {
      c.save();
      c.strokeStyle = 'rgba(56,189,248,0.28)';
      c.lineWidth = 1;
      c.setLineDash([4, 4]);
      c.beginPath();
      c.moveTo(w * 0.5, 0); c.lineTo(w * 0.5, h);
      c.moveTo(0, h * 0.5); c.lineTo(w, h * 0.5);
      c.stroke();
      c.restore();
    }

    const drawSticks: boolean = this.padLayout !== 'touch';
    if (drawSticks) {
      this.drawStick(c, w, h, this.lsOriginX, this.lsOriginY, LS_R, this.lx, this.ly, this.lsOwner !== -1, op);
      this.drawStick(c, w, h, this.rsOriginX, this.rsOriginY, RS_R, this.rx, this.ry, this.rsOwner !== -1, op);
    }

    for (const z of this.zones) {
      const px: number = z.cx * w;
      const py: number = z.cy * h;
      const down: boolean = (this.padButtons & z.bit) !== 0;
      const isEditingThis: boolean = this.editMode && this.editZone === z;
      const pr: number = this.zoneRadiusPx(z.r, w, h) * (down ? 0.91 : 1.0);
      const isFace: boolean = this.isFaceRole(z.role);

      // Build button shape (contoured pill for shoulders/system, circle for face/dpad/L3/R3)
      if (this.isPillRole(z.role)) {
        this.pathPill(c, px, py, pr * 1.24, pr * 0.70);
      } else {
        c.beginPath();
        c.arc(px, py, pr, 0, Math.PI * 2);
      }

      // Layer 1: Dark frosted glass backing (ensures visibility on bright white scenes)
      if (down) {
        c.fillStyle = isFace ? `rgba(244,63,94,${0.56 * op})` : `rgba(56,189,248,${0.52 * op})`;
      } else if (isEditingThis) {
        c.fillStyle = `rgba(56,189,248,${0.30 * op})`;
      } else {
        c.fillStyle = `rgba(8,12,20,${(this.editMode ? 0.56 : 0.44) * op})`;
      }
      c.fill();

      // Layer 2a: Outer dark contrast rim
      c.strokeStyle = `rgba(0,0,0,${0.54 * op})`;
      c.lineWidth = down ? 3.5 : 2.5;
      c.stroke();

      // Layer 2b: Inner specular highlight rim (or accent glow on press)
      if (this.isPillRole(z.role)) {
        this.pathPill(c, px, py, pr * 1.24 - 1, pr * 0.70 - 1);
      } else {
        c.beginPath();
        c.arc(px, py, Math.max(2, pr - 1), 0, Math.PI * 2);
      }
      c.strokeStyle = down
        ? (isFace ? `rgba(251,113,133,${0.98 * op})` : `rgba(125,211,252,${0.98 * op})`)
        : (isEditingThis ? `rgba(56,189,248,${0.95 * op})` : `rgba(255,255,255,${(this.editMode ? 0.78 : 0.46) * op})`);
      c.lineWidth = down || isEditingThis ? 2 : 1.2;
      c.stroke();

      // Layer 3: Crisp vector glyph (D-pad) or high-contrast label with dark drop shadow
      const glyphColor: string = down ? `rgba(255,255,255,${op})` : `rgba(241,245,249,${0.90 * op})`;
      if (this.isDpadRole(z.role)) {
        this.drawChevron(c, z.role, px, py, pr * 0.72, glyphColor);
      } else {
        c.save();
        c.shadowColor = `rgba(0,0,0,${0.72 * op})`;
        c.shadowBlur = 3;
        c.fillStyle = glyphColor;
        const fontPx: number = Math.round(pr * (this.isPillRole(z.role) ? 0.78 : 0.88));
        c.font = `bold ${fontPx}px sans-serif`;
        c.textAlign = 'center';
        c.textBaseline = 'middle';
        c.fillText(z.label, px, py);
        c.restore();
      }
    }
  }

  private exitEditMode(save: boolean): void {
    this.editMode = false;
    this.editZone = null;
    this.activeEditLabel = '';
    this.editDragFinger = -1;
    this.editPinch = -1;
    if (save) {
      this.savePadConfig();
    } else {
      for (const z of this.zones) {
        const d = this.defaultZones.find(q => q.role === z.role);
        if (d) { z.cx = d.cx; z.cy = d.cy; z.r = d.r; }
      }
      this.padOpacity = 1.0;
      this.padScale = 1.0;
      this.stickDeadzone = 0.06;
      if (this.prefs) {
        try {
          this.prefs.deleteSync(Index.PREF_ZONES);
          this.prefs.deleteSync(Index.PREF_OPACITY);
          this.prefs.deleteSync(Index.PREF_SCALE);
          this.prefs.deleteSync(Index.PREF_DEADZONE);
          this.prefs.flush();
          dmhost.log('pad layout restored to the pack default');
        } catch (e) { /* ignore */ }
      }
    }
    this.drawPad();
  }

  /** Dual-rim analog stick respecting padOpacity + cardinal gate ticks + tactile thumbcap. */
  private drawStick(c: CanvasRenderingContext2D, w: number, h: number, cx: number, cy: number, r: number,
                    vx: number, vy: number, active: boolean, op: number): void {
    const px: number = cx * w;
    const py: number = cy * h;
    const pr: number = this.stickRadiusPx(r, w, h);

    // Outer dark frosted well
    c.beginPath();
    c.arc(px, py, pr, 0, Math.PI * 2);
    c.fillStyle = active ? `rgba(8,12,20,${0.48 * op})` : `rgba(8,12,20,${0.34 * op})`;
    c.fill();
    c.strokeStyle = `rgba(0,0,0,${0.50 * op})`;
    c.lineWidth = 2.5;
    c.stroke();

    // Inner specular gate ring
    c.beginPath();
    c.arc(px, py, Math.max(4, pr - 1), 0, Math.PI * 2);
    c.strokeStyle = active ? `rgba(56,189,248,${0.88 * op})` : `rgba(255,255,255,${0.38 * op})`;
    c.lineWidth = active ? 2 : 1.2;
    c.stroke();

    // Subtle cardinal ticks (N/S/E/W)
    c.strokeStyle = `rgba(255,255,255,${0.26 * op})`;
    c.lineWidth = 1.2;
    const tickIn: number = pr * 0.84;
    const tickOut: number = pr * 0.96;
    c.beginPath();
    c.moveTo(px, py - tickIn); c.lineTo(px, py - tickOut);
    c.moveTo(px, py + tickIn); c.lineTo(px, py + tickOut);
    c.moveTo(px - tickIn, py); c.lineTo(px - tickOut, py);
    c.moveTo(px + tickIn, py); c.lineTo(px + tickOut, py);
    c.stroke();

    // Thumbcap
    const kx: number = px + (vx / DM_STICK_MAX) * pr * 0.58;
    const ky: number = py - (vy / DM_STICK_MAX) * pr * 0.58;
    const knob: number = pr * (active ? 0.39 : 0.34);
    if (active) {
      c.beginPath();
      c.arc(kx, ky, knob + 5, 0, Math.PI * 2);
      c.fillStyle = `rgba(56,189,248,${0.28 * op})`;
      c.fill();
    }
    c.beginPath();
    c.arc(kx, ky, knob, 0, Math.PI * 2);
    c.fillStyle = active ? `rgba(241,245,249,${0.90 * op})` : `rgba(226,232,240,${0.48 * op})`;
    c.fill();
    c.strokeStyle = `rgba(0,0,0,${0.48 * op})`;
    c.lineWidth = 1.5;
    c.stroke();

    // Inner concave cap ring
    c.beginPath();
    c.arc(kx, ky, knob * 0.62, 0, Math.PI * 2);
    c.strokeStyle = active ? `rgba(56,189,248,${0.55 * op})` : `rgba(255,255,255,${0.32 * op})`;
    c.lineWidth = 1;
    c.stroke();
  }

  private onKey(event: KeyEvent): void {
    const key: number = event.keyCode;
    const down: boolean = event.type === KeyType.Down;
    // P2.4 probe: a paired gamepad's axes reach the app some way this page does not handle yet (the user reports
    // the sticks do nothing while the buttons work). Log every key event's code once, so one push of each control
    // shows what the platform reports for it; the axis fields (if any) are named by KeyEvent's own declaration.
    {
      const seen: string = `${key}`;
      if (!this.keyProbeSeen.has(seen)) {
        this.keyProbeSeen.add(seen);
        dmhost.log(`key probe: code=${key} type=${event.type} deviceId=${event.deviceId}`);
      }
    }
    // In edit mode keys belong to the editor: Esc (or Enter) saves and leaves; nothing reaches the game (P1.4).
    if (this.editMode) {
      if (down && (key === 1 || key === 2054)) this.exitEditMode(true);   // Esc, Enter
      return;
    }
    const bit: number | undefined = this.keyMap.get(key);
    if (bit !== undefined) {
      this.keyBits = down ? (this.keyBits | bit) : (this.keyBits & ~bit);
      this.pushPad();
      return;
    }
    // Physical gamepad buttons: honor user layout (Nintendo/Xbox), custom remapping, and multi-player slot.
    if (isMenuKeyCode(key, this.ctrlCfg) || key === PAD_KEY_MODE) {
      if (down && this.isGame) this.quickMenuOpen = !this.quickMenuOpen;
      return;
    }
    const padBit: number = resolvePadButtonBit(key, this.ctrlCfg) || padBitFor(key);
    if (padBit !== 0) {
      const slot: number = this.resolveSlotForDevice(event.deviceId);
      if (slot < 0) return; // explicitly disabled in Controller Management
      if (slot === 0 && !this.physicalPadDim && down && this.ctrlCfg.autoHideVirtualPad !== 'keep') {
        this.physicalPadDim = true;
      }
      const st: PhysSlotState = this.physSlots[slot];
      st.buttons = down ? (st.buttons | padBit) : (st.buttons & ~padBit);
      this.pushPhysSlot(slot);
      if (down) dmhost.log(`pad key: slot=P${slot + 1} code=${key} bit=${padBit}`);
      return;
    }
    if (down) {
      // Anything else: log it once so an unmapped button can be identified from the device rather than guessed.
      dmhost.log(`key probe: code=${key} down=1`);
    }
  }

  private onFocusAxis(event: FocusAxisEvent): void {
    if (this.editMode) return;
    // FocusAxisEvent targets the focused view; route to P1 (slot 0) unless explicitly disabled
    const slot: number = 0;
    const st: PhysSlotState = this.physSlots[slot];
    const dz: number = this.ctrlCfg.physDeadzone;
    const trig: number = this.ctrlCfg.triggerThreshold;
    let active: boolean = false;
    event.axisMap.forEach((val: number, axis: AxisModel) => {
      if (!this.axisProbeSeen.has(axis)) {
        this.axisProbeSeen.add(axis);
        dmhost.log(`axis probe: axis=${axis} val=${val.toFixed(3)}`);
      }
      switch (axis) {
        case AxisModel.ABS_X:
          st.lx = scalePhysicalAxis(val, dz, this.ctrlCfg.invertLx);
          if (st.lx !== 0) active = true;
          break;
        case AxisModel.ABS_Y:
          st.ly = scalePhysicalAxis(-val, dz, this.ctrlCfg.invertLy);   // evdev up is -1, Switch up is +32767
          if (st.ly !== 0) active = true;
          break;
        case AxisModel.ABS_Z:
          st.rx = scalePhysicalAxis(val, dz, this.ctrlCfg.invertRx);
          if (st.rx !== 0) active = true;
          break;
        case AxisModel.ABS_RZ:
          st.ry = scalePhysicalAxis(-val, dz, this.ctrlCfg.invertRy);
          if (st.ry !== 0) active = true;
          break;
        case AxisModel.ABS_HAT0X:
          st.hatBits &= ~(DM_BTN_LEFT | DM_BTN_RIGHT);
          if (val < -0.5) { st.hatBits |= DM_BTN_LEFT; active = true; }
          else if (val > 0.5) { st.hatBits |= DM_BTN_RIGHT; active = true; }
          break;
        case AxisModel.ABS_HAT0Y:
          st.hatBits &= ~(DM_BTN_UP | DM_BTN_DOWN);
          if (val < -0.5) { st.hatBits |= DM_BTN_UP; active = true; }
          else if (val > 0.5) { st.hatBits |= DM_BTN_DOWN; active = true; }
          break;
        case AxisModel.ABS_BRAKE:
          if (val > trig) { st.trigBits |= DM_BTN_ZL; active = true; }
          else { st.trigBits &= ~DM_BTN_ZL; }
          break;
        case AxisModel.ABS_GAS:
          if (val > trig) { st.trigBits |= DM_BTN_ZR; active = true; }
          else { st.trigBits &= ~DM_BTN_ZR; }
          break;
        default:
          break;
      }
    });
    if (active && !this.physicalPadDim && this.ctrlCfg.autoHideVirtualPad !== 'keep') {
      this.physicalPadDim = true;
    }
    this.pushPhysSlot(slot);
  }

  // rmdir() answers 13900032 (Directory not empty) for a folder that has content --it is not recursive --so the old data set is walked and removed
  // bottom-up. false: nothing there. A removal that fails throws, and stageData turns that into 'fail': a half-cleared folder must not be recorded.
  private removeTree(path: string): boolean {
    let isDir: boolean = false;
    try {
      isDir = fs.statSync(path).isDirectory();
    } catch (e) {
      return false;
    }
    if (!isDir) {
      fs.unlinkSync(path);
      return true;
    }
    for (const name of fs.listFileSync(path)) {
      this.removeTree(path + '/' + name);
    }
    fs.rmdirSync(path);
    return true;
  }

  // A build that carries its own data packs the game under resources/rawfile/dm and lists it in dm.files.tsv (rawfile directories cannot be
  // listed at run time). The first start --or a start after the data set changed (its stamp is the file's header) --copies it into files/dm,
  // which is what startGame reads. Files are streamed through a fixed buffer: a RomFS holds files of hundreds of MB.
  // 'none': the build carries no data; 'ok': files/dm is complete; 'fail': the copy broke (a partial pack must not be started).
  private async stageData(rootArg: string): Promise<string> {
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return 'none';
    let text: string = '';
    // ---- P2.1 dev data import over loopback, single stream ----
    // The shell domain cannot write the app sandbox and the app cannot read /data/local/tmp (both measured: the
    // SELinux labels data_local_tmp vs debug_hap_data_file do not meet). The pack comes over http instead:
    // devpush serves ONE .nxpk and `hdc rport` forwards the device's loopback to it. The app streams that file to
    // a temp path, then imports it through the same tar reader the picker path uses (PackImport.importPack), so
    // the developer round and the user path share every line of the importer.
    let importBase: string = '';   // '' = no import channel
    dmhost.log('staging: probing the loopback channel');
    try {
      const probe = http.createHttp();
      const r = await probe.request('http://127.0.0.1:' + IMPORT_PORT + '/ping', { method: http.RequestMethod.GET, connectTimeout: 1500, readTimeout: 1500 });
      probe.destroy();
      dmhost.log(`staging: probe answered ${r.responseCode}`);
      if (r.responseCode === 200) importBase = 'http://127.0.0.1:' + IMPORT_PORT;
    } catch (e) {
      // no server: the ordinary rawfile path stands (or the self-test scene)
      const why: string = e instanceof Error ? e.message : JSON.stringify(e);
      dmhost.log('staging: no loopback channel (' + why.substring(0, 80) + ')');
    }
    if (importBase.length) {
      // Stamp first, download second: the container's 80-byte header carries the same stamp the sandbox keeps,
      // so a round whose data is already imported costs one tiny request instead of 14.75 GB. This is what makes
      // a debug round (ship the 4.6 MB entry, restart) independent of the 14.75 GB of game data.
      try {
        const probe2 = http.createHttp();
        const r2 = await probe2.request(importBase + '/stamp', {
          method: http.RequestMethod.GET,
          expectDataType: http.HttpDataType.ARRAY_BUFFER,
          connectTimeout: 5000,
          readTimeout: 10000
        });
        probe2.destroy();
        if (r2.responseCode === 200 && r2.result instanceof ArrayBuffer) {
          const hb: Uint8Array = new Uint8Array(r2.result as ArrayBuffer);
          if (hb.length >= 80) {
            let magic: string = '';
            for (let i = 0; i < 4; i++) magic += String.fromCharCode(hb[i]);
            if (magic === 'NXPK') {
              let st: string = '';
              for (let i = 24; i < 24 + 48; i++) {
                if (hb[i] === 0) break;
                st += String.fromCharCode(hb[i]);
              }
              const cur0: string = readStamp(rootArg);
              dmhost.log(`staging: server pack stamp ${st.substring(0, 12)}, sandbox ${cur0.substring(0, 12) || 'empty'}`);
              if (st.length && cur0.length && st === cur0) {
                dmhost.log('staging: stamp match, skipping the download entirely');
                return 'ok';
              }
            }
          }
        }
      } catch (e) {
        // no /stamp (an older server): fall through to the download, which validates the header itself
      }
      // the single-stream path: requestInStream writes each received chunk straight to disk (an ARRAY_BUFFER
      // result would buffer all 14.75 GB in memory - measured: it dies at ~52 MB with code 2300023), then the
      // shared tar reader imports the temp file.
      // Resume: the download lands in .part and is kept across failures. The next attempt measures it and sends
      // "Range: bytes=<have>-", so a 14.75 GB pull over a flaky link continues where it stopped instead of
      // starting over (the server answers 206 with Content-Range; see pack_server.py).
      let tmp: string = '';
      try {
        const cache: string = this.getUIContext().getHostContext()?.cacheDir ?? '';
        tmp = cache + '/pack.nxpk';
        const part: string = tmp + '.part';
        // A container already downloaded by an earlier round is the cheapest source of all: its header says
        // whether it is complete, so skip both the download and the resume bookkeeping.
        try {
          const done: number = fs.statSync(tmp).size;
          if (done > 80) {
            const infoD: PackInfo = readPackHeader(tmp);
            if (done === 80 + infoD.tarSize) {
              // the container names its own game, as the download path below: a cached pack of another title
              // must not be unpacked over the game this start wants to launch
              const filesD0: string = this.getUIContext().getHostContext()?.filesDir ?? '';
              const dstD: string = gamesDir(filesD0) + '/' + infoD.title;
              const curD: string = readStamp(dstD);
              if (curD.length && curD === infoD.stamp) {
                dmhost.log('staging: the cached pack matches the sandbox stamp, nothing to do');
                return 'ok';
              }
              dmhost.log(`staging: using the cached container (${Math.floor(done / (1 << 20))} MB, stamp ${infoD.stamp.substring(0, 12)})`);
              this.importing = true;
              this.showLauncher = true;
              this.importPct = 0;
              this.importFiles = 0;
              this.importNote = 'unpacking the cached pack';
              const nC: number = await importPack(tmp, dstD, infoD, (p: ImportProgress) => {
                this.importFiles = p.files;
                this.importPct = p.totalBytes > 0 ? Math.min(100, Math.floor(p.bytes * 100 / p.totalBytes)) : 0;
                this.importNote = p.currentName.length ? p.currentName : 'finishing';
              });
              writeStamp(dstD, infoD.stamp);
              this.applySysLang(dstD);
              this.importing = false;
              this.importNote = '';
              dmhost.log(`staging: unpacked ${nC} files from the cached pack`);
              return 'ok';
            }
            dmhost.log(`staging: the cached pack is incomplete (${done} of ${80 + infoD.tarSize})`);
          }
        } catch (e) {
          // no cached container: the download path runs
        }
        // how much of a previous attempt survives
        let have: number = 0;
        try {
          have = fs.statSync(part).size;
        } catch (e) {
          have = 0;
        }
        if (have > 0) {
          dmhost.log(`staging: resuming the download at ${have} bytes`);
        } else {
          try { fs.unlinkSync(part); } catch (e) { }
        }
        const h = http.createHttp();
        let outFile: fs.File | null = null;
        let wrote: number = have;
        let writeErr: string = '';
        let watchdog: number = -1;
        try {
          // append when resuming, truncate when starting fresh
          outFile = fs.openSync(part, have > 0
            ? (fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.APPEND)
            : (fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC));
          dmhost.log(`staging: download target ${part} (fd ${outFile.fd}, from ${have})`);
          // Progress is driven from dataReceive, not from dataReceiveProgress: the latter does not fire for
          // requestInStream on this device (measured: the panel sat at 0% through 5.5 GB), while every chunk
          // arrives in dataReceive. expectTotal comes from the container header once 80 bytes are in.
          let expectTotal: number = 0;
          let lastByteAt: number = Date.now();
          h.on('dataReceive', (data: ArrayBuffer) => {
            if (!outFile || writeErr.length) return;
            try {
              fs.writeSync(outFile.fd, data);
              wrote += data.byteLength;
              lastByteAt = Date.now();
            } catch (e) {
              writeErr = e instanceof Error ? e.message : JSON.stringify(e);
              return;
            }
            if (expectTotal === 0 && wrote >= 80) {
              // read the header back to learn the whole file's size (80 + tarSize)
              try {
                const info0: PackInfo = readPackHeader(part);
                expectTotal = 80 + info0.tarSize;
              } catch (e) {
              }
            }
            if (expectTotal > 0) {
              this.importPct = Math.min(100, Math.floor(wrote * 100 / expectTotal));
              this.importNote = `downloading ${Math.floor(wrote / (1 << 20))} / ${Math.floor(expectTotal / (1 << 20))} MB`;
            } else {
              this.importNote = `downloading ${Math.floor(wrote / (1 << 20))} MB`;
            }
          });
          h.on('dataReceiveProgress', (p: http.DataReceiveProgressInfo) => {
            const total: number = p.totalSize > 0 ? p.totalSize : 0;
            const sofar: number = p.receiveSize;
            if (total > 0) {
              this.importPct = Math.min(100, Math.floor((have + sofar) * 100 / (have + total)));
              this.importNote = `downloading ${Math.floor((have + sofar) / (1 << 20))} / ${Math.floor((have + total) / (1 << 20))} MB`;
            }
            if (sofar > 0 && Math.floor(sofar / (128 << 20)) !== Math.floor((sofar - 1) / (128 << 20))) {
              dmhost.log(`staging: downloaded ${Math.floor((have + sofar) / (1 << 20))} MB`);
            }
          });
          this.importing = true;
          this.importPct = 0;
          this.showLauncher = true;   // the panel carries the progress: show it while the pack streams in
          this.importNote = have > 0 ? `resuming at ${Math.floor(have / (1 << 20))} MB` : 'downloading the pack';
          dmhost.log('staging: requestInStream begins');
          // A TCP half-open socket (the WiFi link drops, the device's socket stays Established) delivers nothing
          // and never errors: measured, the pull sat at 11.32 GB for 17 minutes with a live connection. This
          // watchdog destroys the request after 60 s without a byte, which surfaces as an error, keeps .part, and
          // the next start resumes from exactly there.
          watchdog = setInterval(() => {
            if (Date.now() - lastByteAt > 60000) {
              dmhost.log(`staging: no data for 60 s at ${wrote} bytes - restarting the pull (resumes from .part)`);
              try { h.destroy(); } catch (e) { }
            }
          }, 10000);
          let code: number = 0;
          try {
            const opts: http.HttpRequestOptions = {
              method: http.RequestMethod.GET,
              connectTimeout: 10000,
              // readTimeout is the whole request's budget, not one read: 14.75 GB at the measured 4 MB/s is
              // ~62 minutes, and a 1-hour budget expired with every byte received (dlSz == Content-Length) and
              // still threw 2300028. Six hours covers a slow link with room to spare.
              readTimeout: 21600000
            };
            if (have > 0) {
              opts.header = { 'Range': `bytes=${have}-` };
            }
            code = await h.requestInStream(importBase + '/pack.nxpk', opts);
          } catch (e) {
            // A timeout after the last byte is still a complete file: keep it and let the tar reader judge it.
            const why: string = e instanceof Error ? e.message : JSON.stringify(e);
            dmhost.log(`staging: requestInStream raised (${why.substring(0, 60)}), wrote ${wrote} bytes`);
          }
          dmhost.log(`staging: requestInStream -> ${code}, total ${wrote} bytes${writeErr.length ? ', write error: ' + writeErr : ''}`);
          if (writeErr.length) throw new Error('writing the pack failed: ' + writeErr);
          if (code !== 0 && code !== 200 && code !== 206) throw new Error(`GET /pack.nxpk -> ${code}`);
          if (wrote < 80) throw new Error(`the pack is too short (${wrote} bytes)`);
          // The container's header says how long the file must be. A short file stays as .part and the next
          // attempt resumes it with a Range request; only a complete one is renamed and handed to the reader.
          const hdr: PackInfo = readPackHeader(part);
          const expect: number = 80 + hdr.tarSize;
          dmhost.log(`staging: have ${wrote} of ${expect} bytes (${Math.floor(wrote * 100 / expect)}%)`);
          if (wrote < expect) {
            throw new Error(`incomplete download (${wrote} of ${expect} bytes) - the next start resumes it`);
          }
          try { fs.renameSync(part, tmp); } catch (e) { }
        } finally {
          clearInterval(watchdog);
          h.off('dataReceive');
          h.off('dataReceiveProgress');
          h.destroy();
          if (outFile) {
            try { fs.closeSync(outFile); } catch (e) { }
          }
        }
        if (wrote > 0) {
          const info: PackInfo = readPackHeader(tmp);
          // The container names its own game: import into games/<title>, whatever root the caller passed (that
          // root is the game the library wants to launch, which may not be the one the server is serving).
          const filesD: string = this.getUIContext().getHostContext()?.filesDir ?? '';
          const dst: string = gamesDir(filesD) + '/' + info.title;
          const cur: string = readStamp(dst);
          dmhost.log(`staging: pack ${info.title} stamp ${info.stamp.substring(0, 12)} (sandbox ${cur.substring(0, 12) || 'empty'})`);
          if (cur.length && cur === info.stamp) {
            dmhost.log('staging: stamp match, the sandbox already holds this pack');
            try { fs.unlinkSync(tmp); } catch (e) { }
            this.importing = false;
            this.selectedTitle = info.title;
            this.rootChosen = dst;
            this.refreshLibrary(filesD);
            return 'ok';
          }
          this.importNote = 'importing the pack';
          this.importPct = 0;
          this.importFiles = 0;
          const n: number = await importPack(tmp, dst, info, (p: ImportProgress) => {
            this.importFiles = p.files;
            this.importPct = p.totalBytes > 0 ? Math.min(100, Math.floor(p.bytes * 100 / p.totalBytes)) : 0;
            this.importNote = p.currentName.length ? p.currentName : 'finishing';
          });
          writeStamp(dst, info.stamp);
          this.applySysLang(dst);
          this.importing = false;
          this.importNote = '';
          this.selectedTitle = info.title;
          this.rootChosen = dst;
          this.refreshLibrary(filesD);
          dmhost.log(`staging: imported ${n} files over the loopback into ${dst} (stamp ${info.stamp.substring(0, 12)})`);
          try { fs.unlinkSync(tmp); } catch (e) { }
          return 'ok';
        }
      } catch (e) {
        const why: string = e instanceof Error ? e.message : JSON.stringify(e);
        this.importing = false;
        dmhost.log('staging: the loopback pack import failed: ' + why);
        if (tmp.length) { try { fs.unlinkSync(tmp); } catch (e2) { } }
      }
    }
    if (!text.length) {
      try {
        const man = await ctx.resourceManager.getRawFileContent('dm.files.tsv');
        text = util.TextDecoder.create('utf-8').decodeWithStream(man);
      } catch (e) {
        // no manifest: a build that carries no data pack (the canonical one), not a broken pack: the self-test scene is the right thing to run
        dmhost.log('staging: this build carries no data pack');
        return 'none';
      }
    }
    try {
      const lines = text.split('\n');
      const stamp: string = lines.length && lines[0].startsWith('# DM_DATA ') ? lines[0].substring(10).trim() : '';
      // The pack names its own game, and the caller's root does not: stageData is handed the LIBRARY's selected
      // game, which is not necessarily the one this build carries. Installing Celeste over a build whose library
      // last had Breath of the Wild selected unpacked Celeste's 1.2 GB into 01007EF00011E000, destroying BOTW's
      // data and leaving no 01002B30028F6000 at all (measured 2026-11-16). nx2a-data.json is the pack's own
      // declaration of its title, so the destination comes from it - the loopback path below already does this
      // from the container header.
      let root: string = rootArg;
      {
        let tid: string = '';
        try {
          const raw = await ctx.resourceManager.getRawFileContent('nx2a-data.json');
          const meta = JSON.parse(util.TextDecoder.create('utf-8').decodeWithStream(raw)) as Record<string, Object>;
          const t = meta['title_id'];
          if (typeof t === 'string' && /^[0-9A-Fa-f]{16}$/.test(t)) tid = t.toUpperCase();
        } catch (e) {
          // no manifest of its own (a pack from before nx2a-data.json): the caller's root stands
        }
        if (tid.length) {
          const filesD: string = ctx.filesDir;
          const named: string = gamesDir(filesD) + '/' + tid;
          if (named !== root) dmhost.log(`staging: the pack is ${tid}, not the selected ${root.substring(root.lastIndexOf('/') + 1)}: staging into ${named}`);
          root = named;
        }
      }
      const stampPath: string = root + '/.stamp';
      let cur: string = '';
      try {
        cur = fs.readTextSync(stampPath).trim();
      } catch (e) {
        cur = '';
      }
      if (stamp.length && cur === stamp) return 'ok';
      try {
        fs.mkdirSync(root, true);
      } catch (e) {
      }
      // A new data set replaces the old one whole: the pack owns these three folders (porter/datapack.py OWNED), and a file an older version had, or a
      // DLC the pack no longer carries, would otherwise stay behind and be read as if the pack still had it.
      let cleared: number = 0;
      for (const owned of ['mods', 'RomFS', 'aoc']) {
        if (!this.removeTree(root + '/' + owned)) continue;   // an error here stops the stage: a half-cleared folder must not be called done
        cleared++;
      }
      if (cleared) dmhost.log(`staging: removed the previous data set (${cleared} folders)`);
      let n: number = 0;
      const chunk: ArrayBuffer = new ArrayBuffer(1 << 20);
      // A pack larger than the 4 GB one signed HAP can carry is split over feature modules (data1, data2, ...): the manifest's third column names the
      // module that holds the file, and that module's resourceManager hands out its rawfd (createModuleContext is what reaches a sibling module's files).
      const rms: Map<string, resourceManager.ResourceManager> = new Map();
      for (let i = 1; i < lines.length; i++) {
        const line: string = lines[i];
        if (!line.length) continue;
        const parts: string[] = line.split('\t');
        const rel: string = parts[0];
        const mod: string = parts.length > 2 ? parts[2] : 'entry';
        const dst: string = root + '/' + rel;
        const dir: string = dst.substring(0, dst.lastIndexOf('/'));
        try {
          fs.mkdirSync(dir, true);
        } catch (e) {
        }
        // The loopback import: fetch the file over http into the sandbox (the shell domain cannot write here,
        // and the app cannot read the shell's tmp - the loopback is the one channel both sides reach)
        if (importBase.length) {
          const h = http.createHttp();
          try {
            const url: string = importBase + '/' + rel;
            const r = await h.request(url, { method: http.RequestMethod.GET, expectDataType: http.HttpDataType.ARRAY_BUFFER, connectTimeout: 10000, readTimeout: 120000 });
            if (r.responseCode !== 200 || !(r.result instanceof ArrayBuffer)) throw new Error(`GET ${rel} -> ${r.responseCode}`);
            const buf: ArrayBuffer = r.result as ArrayBuffer;
            const f = fs.openSync(dst, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
            try {
              fs.writeSync(f.fd, buf);
            } finally {
              fs.closeSync(f);
            }
          } finally {
            h.destroy();
          }
          n++;
          if (n % 2000 === 0) dmhost.log(`staged ${n} files`);
          continue;
        }
        let rm: resourceManager.ResourceManager = ctx.resourceManager;
        if (mod !== 'entry' && mod.length) {
          let part: resourceManager.ResourceManager | undefined = rms.get(mod);
          if (part === undefined) {
            part = ctx.createModuleContext(mod).resourceManager;
            rms.set(mod, part);
          }
          rm = part;
        }
        const rf = await rm.getRawFd('dm/' + rel);
        const f = fs.openSync(dst, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
        try {
          // ReadOptions.offset is counted from the file pointer, which reading advances (start position = filePointer + offset), so seeking once and
          // then reading without an offset is the only form that stays correct across chunks
          fs.lseek(rf.fd, rf.offset, fs.WhenceType.SEEK_SET);
          let done: number = 0;
          while (done < rf.length) {
            const want: number = Math.min(chunk.byteLength, rf.length - done);
            const got: number = fs.readSync(rf.fd, chunk, { length: want });
            if (got <= 0) break;
            fs.writeSync(f.fd, chunk, { length: got });
            done += got;
          }
          if (done !== rf.length) throw new Error(`short copy of ${rel}: ${done}/${rf.length}`);
        } finally {
          fs.closeSync(f);
          await rm.closeRawFd('dm/' + rel);
        }
        n++;
        if (n % 200 === 0) dmhost.log(`staged ${n} files`);
      }
      const sf = fs.openSync(stampPath, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
      try {
        fs.writeSync(sf.fd, stamp);
      } finally {
        fs.closeSync(sf);
      }
      dmhost.log(`staged ${n} files (stamp ${stamp.substring(0, 12)})`);
      return 'ok';
    } catch (e) {
      // a business exception carries only {code, message}: String(e) is '[object Object]' and says nothing (measured on this page's first versions)
      const why: string = e instanceof Error ? e.message : JSON.stringify(e);
      dmhost.log(`staging failed: ${why}`);
      return 'fail';
    }
  }

  // The surface is reported on every load: a rotation or a trip to the background destroys the XComponent and hands us a new one.
  private reportSurface(): void {
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    const root: string = this.activeRoot(files);   // the selected game's directory (P2.1 multi-game layout)
    const surfaceId: string = this.controller.getXComponentSurfaceId();
    // the surface's own pixels, not the layout's vp and not the display's size (which is the whole screen in split screen or a free-form window)
    let w: number = 0;
    let h: number = 0;
    try {
      const r = this.controller.getXComponentSurfaceRect();
      w = Math.round(r.surfaceWidth);
      h = Math.round(r.surfaceHeight);
    } catch (e) {
      dmhost.log(`surface rect failed: ${e}`);
    }
    if (!w || !h) {
      try {
        const d = display.getDefaultDisplaySync();
        w = d.width;
        h = d.height;
      } catch (e) {
        dmhost.log(`display query failed: ${e}`);
      }
    }
    if (!w || !h) {
      w = 1280;
      h = 720;
    }
    dmhost.log(`surfaceId=${surfaceId} ${w}x${h} root=${root}`);
    this.status = `dm: surface ${w}x${h}`;
    dmhost.setSurfaceId(surfaceId, w, h);
  }

  /**
   * P2.1: pick a .nxpk with the system document picker and import it into the sandbox.
   *
   * The picker needs no permission declaration: it is a system UI that hands the app a URI it may read. The
   * import itself is a single sequential pass over the tar (PackImport.importPack), so a 41k-file pack costs one
   * read instead of 41k requests. The stamp makes a repeat pick a no-op.
   */
  private async addGame(): Promise<void> {
    if (this.importing) return;
    this.importNote = '';
    let uri: string = '';
    try {
      const ctx = this.getUIContext().getHostContext();
      if (!ctx) throw new Error('no host context');
      const opt = new picker.DocumentSelectOptions();
      opt.maxSelectNumber = 1;
      opt.fileSuffixFilters = ['Game pack|.nxpk'];
      const viewPicker = new picker.DocumentViewPicker(ctx);
      // the picker's document method is select() (the document options pick the document UI, not the photo one)
      const uris: string[] = await viewPicker.select(opt);
      if (!uris || uris.length === 0) return;   // the user cancelled
      uri = uris[0];
    } catch (e) {
      this.importNote = `the picker failed: ${e}`;
      dmhost.log(this.importNote);
      return;
    }
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    this.importing = true;
    this.importFiles = 0;
    this.importPct = 0;
    this.importNote = 'reading the pack header';
    try {
      const info: PackInfo = readPackHeader(uri);
      dmhost.log(`pack: title ${info.title}, stamp ${info.stamp.substring(0, 12)}, tar ${info.tarSize} bytes`);
      // The pack's own title ID names its directory: two games coexist without a shared root, and the native
      // layer is handed whichever one the library selects.
      const root: string = gamesDir(files) + '/' + info.title;
      const cur: string = readStamp(root);
      if (cur.length && cur === info.stamp) {
        this.importNote = `this pack is already imported (stamp ${info.stamp.substring(0, 12)})`;
        dmhost.log('import: stamp match, nothing to do');
        this.importing = false;
        this.showLauncher = false;
        this.refreshLibrary(files);
        this.started = false;
        await this.startOnce();
        return;
      }
      this.importNote = 'importing';
      const n: number = await importPack(uri, root, info, (p: ImportProgress) => {
        this.importFiles = p.files;
        this.importPct = p.totalBytes > 0 ? Math.min(100, Math.floor(p.bytes * 100 / p.totalBytes)) : 0;
        this.importNote = p.currentName.length ? p.currentName : 'finishing';
      });
      writeStamp(root, info.stamp);
      this.applySysLang(root);
      this.importNote = `imported ${n} files (stamp ${info.stamp.substring(0, 12)})`;
      dmhost.log(`import: ${n} files into ${root}, stamp ${info.stamp.substring(0, 12)}`);
      this.importing = false;
      this.showLauncher = false;
      this.selectedTitle = info.title;
      this.rootChosen = root;
      this.refreshLibrary(files);
      this.started = false;   // let startOnce run again now that data is present
      await this.startOnce();
    } catch (e) {
      const why: string = e instanceof Error ? e.message : JSON.stringify(e);
      this.importNote = `import failed: ${why}`;
      dmhost.log(`import failed: ${why}`);
      this.importing = false;
    }
  }

  /**
   * Move a pre-multi-game sandbox (files/dm, the single flat layout) into the library.
   *
   * Builds before this change put the game straight in files/dm. Renaming that directory is one operation and
   * keeps the 14.75 GB in place, where re-importing would cost an hour. The title comes from the pack's own
   * nx2a-data.json, or the profile the app was built for.
   */
  private migrateLegacySandbox(filesDir: string): void {
    const legacy: string = filesDir + '/dm';
    try {
      if (!fs.accessSync(legacy)) return;   // nothing to move
    } catch (e) {
      return;
    }
    // already migrated (or a games/ tree exists): leave the old directory alone, it is harmless
    let title: string = '';
    try {
      const text: string = fs.readTextSync(legacy + '/nx2a-data.json');
      const j = JSON.parse(text) as Record<string, Object>;
      const t = j['title_id'];
      if (typeof t === 'string' && /^[0-9A-Fa-f]{16}$/.test(t)) title = t;
    } catch (e) {
      title = '';
    }
    if (!title.length) title = '01007EF00011E000';   // the profile this build was made for
    const dst: string = gamesDir(filesDir) + '/' + title;
    try {
      fs.mkdirSync(gamesDir(filesDir), true);
    } catch (e) {
    }
    let dstExists: boolean = false;
    try {
      dstExists = fs.accessSync(dst);
    } catch (e) {
      dstExists = false;
    }
    if (dstExists) return;   // a real import already owns this title: do not overwrite it
    try {
      fs.renameSync(legacy, dst);
      dmhost.log(`migrated the flat sandbox ${legacy} -> ${dst}`);
    } catch (e) {
      dmhost.log(`migration of ${legacy} failed: ${e}`);
    }
  }

  private async startOnce(): Promise<void> {
    if (this.starting || (this.started && this.isGame)) return;   // a game owns the native thread for the life of the process
    this.starting = true;
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    const cache: string = ctx?.cacheDir ?? '';
    this.migrateLegacySandbox(files);
    this.refreshLibrary(files);
    // The library hands the chosen title over through preferences and pushes this page: its surface is up by the
    // time onLoad runs, so this is the one place startGame can be called with a window.
    const wanted: string = await this.takeLaunchTarget();
    const root: string = wanted.length > 0 ? gamesDir(files) + '/' + wanted : this.activeRoot(files);
    // Keep selectedTitle & rootChosen synced to the actual launched game so InGameDrawer, CheatsSheet,
    // ReportSheet, and ConfirmDialog never display games[0] when another title was launched.
    const launchedId: string = wanted.length > 0
      ? wanted.toUpperCase()
      : root.substring(root.lastIndexOf('/') + 1).toUpperCase();
    if (/^[0-9A-F]{16}$/.test(launchedId)) {
      this.selectedTitle = launchedId;
    }
    this.rootChosen = root;
    // The settings page's "adjust layout" trip: open the editor instead of starting a game. It has to happen
    // after loadPadConfig, which runs below, so the flag is applied at the end of startOnce.
    dmhost.log(`startOnce: root=${root} wanted=${wanted} starting=${this.starting} started=${this.started} isGame=${this.isGame} edit=${this.pendingEditOnLoad}`);
    // P2.1: the sandbox is the source of truth. A pack imported through the picker (or a loopback round) leaves
    // its stamp in .stamp, and the game starts straight from it - no HAP staging, no per-file copy, no import.
    const staged: string = await this.stageData(root);
    dmhost.log('startOnce: stageData -> ' + staged);
    let hasGame: boolean = false;
    try {
      // the packed layout mirrors the Android pack: mods/ (the rewritten AArch64 or translated ARM32 modules) and RomFS/ beside env.txt and shaders.dmsv
      const hasMain: boolean = fs.accessSync(root + '/mods/main.patched.bin') || fs.accessSync(root + '/mods/main.tr.bin');
      hasGame = staged !== 'fail' && hasMain && fs.accessSync(root + '/RomFS');
    } catch (e) {
      hasGame = false;
    }
    if (this.pendingEditOnLoad && hasGame) {
      // The settings page's "adjust layout" trip: show the pad over the surface WITHOUT starting the guest.
      // startGame is one-shot per process and the guest never returns, so launching here would leave the editor
      // unreachable - the whole reason for this path. The demo scene gives the canvas a backdrop to sit on.
      this.pendingEditOnLoad = false;
      this.isGame = true;
    this.requestPadFocus();
      this.status = 'dm: pad layout';
      dmhost.log('startOnce: pad editor only, the game is not started');
      this.loadPadConfig(root);
      dmhost.startDemo();
      setTimeout(() => {
        this.editMode = true;
        this.editZone = null;
        this.editDragFinger = -1;
        this.editPinch = -1;
      }, 300);
    } else if (hasGame) {
      this.pendingEditOnLoad = false;
      this.isGame = true;
    this.requestPadFocus();
      this.status = 'dm: game';
      dmhost.log('starting the game');
      // Stop the self-test scene first. Without this the demo thread (demo_ohos.c's g_run) keeps presenting to the
      // same OHNativeWindow while the guest builds its own surface and swapchain on it — two presenters on one
      // window, which is the intermittent black screen this path was reported with. The no-game branch below has
      // always called it; this branch was the one that forgot.
      dmhost.stopDemo();
      this.loadPadConfig(root);   // P1.4: the pack's default layout and the user's saved layout (async, draws when loaded)
      this.applySavedOpMode();
      // Remember this launch: the library lists recently launched games first, so this one is leftmost next time.
      markGameLaunched(root);
      this.applySysLang(root);
      dmhost.startGame(root, files + '/save', cache);
    } else {
      this.pendingEditOnLoad = false;
      if (staged === 'fail') dmhost.log('the data pack is incomplete: the game is not started');
      else if (!hasGame) dmhost.log('no game in the sandbox, starting the self-test scene');
      this.isGame = false;
      this.status = staged === 'fail' ? 'dm: self-test (the pack did not stage)' : 'dm: self-test';
      this.showLauncher = false;
      dmhost.stopDemo();   // a surface that came back after onDestroy starts the scene once more
      dmhost.startDemo();
      // No game to start: this page has no library of its own any more, so hand control back to pages/LibraryPage
      // (replaceUrl: the game page leaves the stack, and the system's back from the library goes to the home screen).
      router.replaceUrl({ url: 'pages/LibraryPage' }).catch((e: Error) => {
        dmhost.log(`library: return after a failed start: ${e.message}`);
      });
    }
    this.started = true;
    this.starting = false;
  }

  build() {
    Stack() {
      XComponent({ id: 'dmhost', type: XComponentType.SURFACE, controller: this.controller })
        .width(this.surfaceW)
        .height(this.surfaceH)
        .onLoad(() => {
          this.reportSurface();
          this.startOnce();
        })
        .onDestroy(() => {
          dmhost.stopDemo();
          dmhost.surfaceLost();
        })
      // Touch capture lives on Canvas (beneath PadEditBar / HUD / Drawer / Dialogs) so ArkUI routes toolbar taps cleanly.
      Canvas(this.ctx)
        .width('100%')
        .height('100%')
        .onReady(() => this.drawPad())
        .onTouch((event: TouchEvent) => this.handleTouch(event))

      // Top-center low-profile dynamic menu capsule (DiagHud owns the corner telemetry pill)
      InGameHud({
        visible: this.isGame && !this.editMode && !this.quickMenuOpen && !this.reportSheetOpen && !this.exiting,
        recording: this.recording,
        fpsVisible: false,
        hudRightCorner: this.hudRightCorner,
        hudMode: 0,
        fpsNow: this.fpsNow,
        fpsAvgMs: this.fpsAvgMs,
        fpsAvg10: this.fpsAvg10,
        frameNumber: 0,
        onOpenMenu: () => {
          this.recording = this.recState();
          this.cheatsBadge = cheatsSummaryBadge(readCheatsSnapshot());
          this.quickMenuOpen = true;
        },
        onCycleHud: () => {
          this.hudMode = (this.hudMode + 1) % 3;
          this.fpsVisible = this.hudMode > 0;
        }
      })

      // Live Diagnostic / FPS Telemetry HUD (Off / Compact / Pro)
      DiagHud({
        visible: this.isGame && !this.editMode && !this.exiting && this.hudMode > 0,
        mode: this.hudMode,
        rightCorner: this.hudRightCorner,
        onCycleMode: () => {
          this.hudMode = (this.hudMode + 1) % 3;
          this.fpsVisible = this.hudMode > 0;
        },
        onOpenLogs: () => {
          this.quickMenuOpen = false;
          this.reportSheetOpen = true;
        }
      })

      if (!this.isGame) {
        Text(this.status)
          .fontSize(12)
          .fontColor('#808080')
          .align(Alignment.BottomStart)
          .margin({ left: 12, bottom: 8 })
      }

      // Slim floating Pad Editor toolbar (above Canvas, zero coordinate hit-test hack)
      PadEditBar({
        visible: this.editMode,
        padOpacity: this.padOpacity,
        padScale: this.padScale,
        stickDeadzone: this.stickDeadzone,
        activeZoneLabel: this.activeEditLabel,
        onOpacityDelta: (d: number) => {
          this.padOpacity = Math.min(1.0, Math.max(0.2, Math.round((this.padOpacity + d) * 10) / 10));
          this.drawPad();
        },
        onScaleDelta: (d: number) => {
          this.padScale = Math.min(1.6, Math.max(0.6, Math.round((this.padScale + d) * 100) / 100));
          this.drawPad();
        },
        onDeadzoneDelta: (d: number) => {
          this.stickDeadzone = Math.min(0.20, Math.max(0.02, Math.round((this.stickDeadzone + d) * 100) / 100));
          this.savePadConfig();
        },
        onReset: () => this.exitEditMode(false),
        onDone: () => this.exitEditMode(true)
      })

      // Frosted slide-over Quick Drawer
      InGameDrawer({
        visible: this.quickMenuOpen,
        gameTitle: this.activeGameName(),
        gameIconPath: this.activeGameIconUri(),
        audioVolume: this.audioVolume,
        audioMuted: this.audioMuted,
        padVisible: this.padVisible,
        padOpacity: this.padOpacity,
        padScale: this.padScale,
        stickDeadzone: this.stickDeadzone,
        hapticsEnabled: this.hapticsEnabled,
        floatingStick: this.floatingStick,
        hudMode: this.hudMode,
        hudRightCorner: this.hudRightCorner,
        aspectMode: this.aspectMode,
        recording: this.recording,
        connectedPads: this.connectedPads,
        faceLayout: this.ctrlFaceLayout,
        autoHideVirtualPad: this.ctrlAutoHidePad,
        cheatsBadge: this.cheatsBadge,
        onClose: () => { this.quickMenuOpen = false; },
        onVolumeDelta: (d: number) => {
          this.audioVolume = Math.min(100, Math.max(0, this.audioVolume + d));
          this.audioMuted = this.audioVolume === 0;
          this.applyGameAudio();
        },
        onToggleMute: () => {
          this.audioMuted = !this.audioMuted;
          this.applyGameAudio();
        },
        onTogglePadVisible: (v: boolean) => {
          this.padVisible = v;
          this.drawPad();
        },
        onOpacityDelta: (d: number) => {
          this.padOpacity = Math.min(1.0, Math.max(0.2, Math.round((this.padOpacity + d) * 10) / 10));
          this.savePadConfig();
          this.drawPad();
        },
        onScaleDelta: (d: number) => {
          this.padScale = Math.min(1.6, Math.max(0.6, Math.round((this.padScale + d) * 100) / 100));
          this.savePadConfig();
          this.drawPad();
        },
        onDeadzoneDelta: (d: number) => {
          this.stickDeadzone = Math.min(0.20, Math.max(0.02, Math.round((this.stickDeadzone + d) * 100) / 100));
          this.savePadConfig();
        },
        onToggleHaptics: (v: boolean) => {
          this.hapticsEnabled = v;
          this.savePadConfig();
        },
        onToggleFloatingStick: (v: boolean) => {
          this.floatingStick = v;
          this.savePadConfig();
        },
        onOpenPadEditor: () => {
          this.quickMenuOpen = false;
          this.padVisible = true;
          this.editMode = true;
          this.drawPad();
        },
        onSetHudMode: (m: number) => {
          this.hudMode = m;
          this.fpsVisible = m > 0;
        },
        onSetHudCorner: (right: boolean) => {
          this.hudRightCorner = right;
        },
        onSetAspectMode: (mode: string) => {
          this.setAspectMode(mode);
        },
        onSetFaceLayout: (mode: string) => {
          if (mode === 'nintendo' || mode === 'xbox') {
            this.updateControllerQuickPref(mode as FaceLayoutMode, undefined);
          }
        },
        onSetAutoHidePad: (mode: string) => {
          if (mode === 'dim' || mode === 'hide' || mode === 'keep') {
            this.updateControllerQuickPref(undefined, mode as AutoHidePadMode);
          }
        },
        onToggleRecording: () => { this.toggleRecording(); },
        onOpenCheats: () => {
          this.quickMenuOpen = false;
          this.cheatsSheetOpen = true;
        },
        onOpenReport: () => {
          this.quickMenuOpen = false;
          this.reportSheetOpen = true;
        },
        onRequestExit: () => {
          this.quickMenuOpen = false;
          this.exitToLibrary();
        }
      })

      // In-game Atmosphère Cheat VM overlay
      CheatsSheet({
        visible: this.cheatsSheetOpen,
        gameRoot: this.rootChosen,
        gameTitle: this.activeGameName(),
        onClose: () => { this.cheatsSheetOpen = false; },
        onStateChanged: () => {
          this.cheatsBadge = cheatsSummaryBadge(readCheatsSnapshot());
        }
      })

      // In-game structured diagnostic report sheet
      ReportSheet({
        visible: this.reportSheetOpen,
        titleId: this.activeTitleId(),
        gameName: this.activeGameName(),
        inGame: true,
        onClose: () => { this.reportSheetOpen = false; }
      })

      // Native software keyboard modal (nn::swkbd::ShowKeyboard)
      if (this.kbdVisible) {
        Stack({ alignContent: Alignment.Center }) {
          Column()
            .width('100%')
            .height('100%')
            .backgroundColor('rgba(4,6,12,0.74)')
            .onClick(() => this.submitTextInput(false))

          Column({ space: 14 }) {
            Text(this.kbdTitle)
              .fontSize(18)
              .fontWeight(FontWeight.Bold)
              .fontColor('#FFFFFF')
              .width('100%')
              .textAlign(TextAlign.Center)

            if (this.kbdSub.length > 0) {
              Text(this.kbdSub)
                .fontSize(Font.caption + 1)
                .fontColor('rgba(203,213,225,0.78)')
                .width('100%')
                .textAlign(TextAlign.Center)
            }

            TextInput({
              text: this.kbdText,
              placeholder: this.kbdGuide.length > 0 ? this.kbdGuide : '请输入内容'
            })
              .width('100%')
              .height(44)
              .fontSize(16)
              .fontColor('#FFFFFF')
              .placeholderColor('rgba(148,163,184,0.7)')
              .backgroundColor('rgba(255,255,255,0.10)')
              .borderRadius(10)
              .maxLength(this.kbdMaxChars > 0 ? this.kbdMaxChars : 64)
              .enterKeyType(EnterKeyType.Done)
              .defaultFocus(true)
              .onChange((val: string) => { this.kbdText = val; })
              .onSubmit(() => { this.submitTextInput(true); })

            Row({ space: 12 }) {
              Button('取消')
                .layoutWeight(1)
                .height(42)
                .fontSize(Font.label - 1)
                .fontColor('#F1F5F9')
                .backgroundColor('rgba(255,255,255,0.08)')
                .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
                .borderRadius(Radius.full)
                .onClick(() => this.submitTextInput(false))

              Button('确认')
                .layoutWeight(1)
                .height(42)
                .fontSize(Font.label - 1)
                .fontWeight(FontWeight.Medium)
                .fontColor('#FFFFFF')
                .backgroundColor(Semantic.accent)
                .opacity(this.kbdMinChars > 0 && this.kbdText.length < this.kbdMinChars ? 0.4 : 1.0)
                .enabled(!(this.kbdMinChars > 0 && this.kbdText.length < this.kbdMinChars))
                .borderRadius(Radius.full)
                .onClick(() => this.submitTextInput(true))
            }
            .width('100%')
          }
          .width(360)
          .padding(20)
          .backgroundColor('rgba(15,23,42,0.94)')
          .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: 18 })
          .borderRadius(18)
          .shadow({ radius: 32, color: 'rgba(0,0,0,0.65)', offsetX: 0, offsetY: 12 })
        }
        .width('100%')
        .height('100%')
        .zIndex(Z.modal + 10)
      }

      // Safe exit confirmation (returns smoothly to LibraryPage via ExitFlow)
      ConfirmDialog({
        visible: this.confirmExit,
        title: `退出 ${this.activeGameName()}？`,
        body: '存档与管线状态将自动落盘，未手动保存的局内进度可能丢失。',
        confirmLabel: '保存并退出',
        cancelLabel: '继续游戏',
        destructive: true,
        iconUri: this.activeGameIconUri(),
        onConfirm: () => { this.exitToLibrary(); },
        onCancel: () => { this.confirmExit = false; }
      })

      // Dark exiting transition scrim (prevents white flash during restartApp)
      if (this.exiting) {
        Column({ space: Space.s3 }) {
          LoadingProgress().width(36).height(36).color(Semantic.accent)
          Text('正在保存并返回游戏库…')
            .fontSize(Font.body)
            .fontWeight(FontWeight.Medium)
            .fontColor(TextToken.primary)
        }
        .width('100%')
        .height('100%')
        .justifyContent(FlexAlign.Center)
        .alignItems(HorizontalAlign.Center)
        .backgroundColor(Bg.base)
        .zIndex(Z.toast)
      }
    }
    .id('dm_pad_root')
    .width('100%')
    .height('100%')
    .backgroundColor(Color.Black)
    .focusable(true)
    .focusOnTouch(true)
    .defaultFocus(true)
    .onAppear(() => this.requestPadFocus())
    .onAreaChange((_oldValue: Area, newValue: Area) => {
      const w = newValue.width as number;
      const h = newValue.height as number;
      if (w > 0 && h > 0) {
        this.overlayW = w;
        this.overlayH = h;
        this.aspect = h / w;
        this.updateSurfaceBounds();
        this.drawPad();
        if (this.fpsTimer < 0 && this.fpsVisible) this.fpsTimer = setInterval(() => this.fpsPoll(), 500);
      }
    })
    .onKeyEvent((event: KeyEvent) => this.onKey(event))
    .onFocusAxisEvent((event: FocusAxisEvent) => this.onFocusAxis(event))
  }
}
