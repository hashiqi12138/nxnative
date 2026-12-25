/*
 * ControllerManager.ets - Unified physical controller configuration, button remapping,
 * Nintendo/Xbox face-layout presets, multi-player slot assignment, and input device helpers.
 *
 * Persisted in preferences store 'controller' so SettingsPage, ControllerPage, and Index
 * stay strictly in sync.
 */

import { preferences } from '@kit.ArkData';
import { common } from '@kit.AbilityKit';
import { inputDevice } from '@kit.InputKit';
import { PAD_KEY_CANDIDATES, PAD_KEY_MODE, PadKeyMap } from '../pages/ControllerProbe';

export const PREF_CONTROLLER: string = 'controller';
export const DM_STICK_MAX_VAL: number = 32767;

export type FaceLayoutMode = 'nintendo' | 'xbox';
export type AutoHidePadMode = 'dim' | 'hide' | 'keep';

export interface SwitchActionDef {
  id: string;
  label: string;
  bit: number;
  defaultCode: number;
  isMenu?: boolean;
}

export const SWITCH_ACTIONS: SwitchActionDef[] = [
  { id: 'A', label: 'A 键', bit: 1 << 0, defaultCode: 2301 },
  { id: 'B', label: 'B 键', bit: 1 << 1, defaultCode: 2302 },
  { id: 'X', label: 'X 键', bit: 1 << 2, defaultCode: 2304 },
  { id: 'Y', label: 'Y 键', bit: 1 << 3, defaultCode: 2305 },
  { id: 'L', label: 'L (左肩键)', bit: 1 << 6, defaultCode: 2307 },
  { id: 'R', label: 'R (右肩键)', bit: 1 << 7, defaultCode: 2308 },
  { id: 'ZL', label: 'ZL (左扳机)', bit: 1 << 8, defaultCode: 2309 },
  { id: 'ZR', label: 'ZR (右扳机)', bit: 1 << 9, defaultCode: 2310 },
  { id: 'L3', label: 'L3 (左摇杆下压)', bit: 1 << 4, defaultCode: 2314 },
  { id: 'R3', label: 'R3 (右摇杆下压)', bit: 1 << 5, defaultCode: 2315 },
  { id: 'Plus', label: '+ (Start)', bit: 1 << 10, defaultCode: 2312 },
  { id: 'Minus', label: '− (Select)', bit: 1 << 11, defaultCode: 2311 },
  { id: 'Up', label: '十字键 上', bit: 1 << 13, defaultCode: 2012 },
  { id: 'Down', label: '十字键 下', bit: 1 << 15, defaultCode: 2013 },
  { id: 'Left', label: '十字键 左', bit: 1 << 12, defaultCode: 2014 },
  { id: 'Right', label: '十字键 右', bit: 1 << 14, defaultCode: 2015 },
  { id: 'Menu', label: '呼出快捷菜单 (Home)', bit: 0, defaultCode: PAD_KEY_MODE, isMenu: true },
];

export interface ControllerConfig {
  /** 'nintendo': right=A, bottom=B; 'xbox': swap A<->B and X<->Y on default mapping. */
  faceLayout: FaceLayoutMode;
  /** Physical stick deadzone (0.02..0.30). */
  physDeadzone: number;
  /** Analog trigger (ZL/ZR) activation threshold (0.05..0.80). */
  triggerThreshold: number;
  /** Axis inversion flags. */
  invertLx: boolean;
  invertLy: boolean;
  invertRx: boolean;
  invertRy: boolean;
  /** Virtual overlay behavior when physical pad input is active. */
  autoHideVirtualPad: AutoHidePadMode;
  /** Custom actionId -> OHOS keyCode overrides. */
  customBindings: Record<string, number>;
  /** Device name -> assigned player slot (0..3 for P1..P4, -1 = disabled). */
  playerSlots: Record<string, number>;
}

export interface ManagedPadDevice {
  id: number;
  name: string;
  sources: string;
  isPad: boolean;
  /** Assigned player slot (0..3 for P1..P4, -1 = disabled / not a pad). */
  slot: number;
}

export function defaultControllerConfig(): ControllerConfig {
  return {
    faceLayout: 'nintendo',
    physDeadzone: 0.10,
    triggerThreshold: 0.25,
    invertLx: false,
    invertLy: false,
    invertRx: false,
    invertRy: false,
    autoHideVirtualPad: 'dim',
    customBindings: {},
    playerSlots: {}
  };
}

export function cloneControllerConfig(src: ControllerConfig): ControllerConfig {
  const customCopy: Record<string, number> = {};
  const customKeys: string[] = Object.keys(src.customBindings);
  for (let i = 0; i < customKeys.length; i++) {
    const k: string = customKeys[i];
    customCopy[k] = src.customBindings[k];
  }
  const slotsCopy: Record<string, number> = {};
  const slotKeys: string[] = Object.keys(src.playerSlots);
  for (let i = 0; i < slotKeys.length; i++) {
    const k: string = slotKeys[i];
    slotsCopy[k] = src.playerSlots[k];
  }
  return {
    faceLayout: src.faceLayout,
    physDeadzone: src.physDeadzone,
    triggerThreshold: src.triggerThreshold,
    invertLx: src.invertLx,
    invertLy: src.invertLy,
    invertRx: src.invertRx,
    invertRy: src.invertRy,
    autoHideVirtualPad: src.autoHideVirtualPad,
    customBindings: customCopy,
    playerSlots: slotsCopy
  };
}

function clampNum(v: number, min: number, max: number, fallback: number): number {
  if (typeof v !== 'number' || Number.isNaN(v)) return fallback;
  return Math.min(max, Math.max(min, v));
}

function parseNumberRecord(raw: string): Record<string, number> {
  const out: Record<string, number> = {};
  if (raw.length === 0) return out;
  try {
    const parsed: Object = JSON.parse(raw) as Object;
    if (parsed && typeof parsed === 'object') {
      const rec: Record<string, Object> = parsed as Record<string, Object>;
      const keys: string[] = Object.keys(rec);
      for (let i = 0; i < keys.length; i++) {
        const k: string = keys[i];
        const val: Object = rec[k];
        if (typeof val === 'number' && !Number.isNaN(val)) {
          out[k] = Math.round(val);
        }
      }
    }
  } catch (_e) {
    // ignore corrupt JSON
  }
  return out;
}

export async function loadControllerConfig(ctx: common.Context): Promise<ControllerConfig> {
  const cfg: ControllerConfig = defaultControllerConfig();
  try {
    const p: preferences.Preferences = await preferences.getPreferences(ctx, PREF_CONTROLLER);
    const fl: string = p.getSync('faceLayout', 'nintendo') as string;
    if (fl === 'nintendo' || fl === 'xbox') cfg.faceLayout = fl;
    cfg.physDeadzone = clampNum(p.getSync('physDeadzone', 0.10) as number, 0.02, 0.30, 0.10);
    cfg.triggerThreshold = clampNum(p.getSync('triggerThreshold', 0.25) as number, 0.05, 0.80, 0.25);
    cfg.invertLx = (p.getSync('invertLx', false) as boolean) === true;
    cfg.invertLy = (p.getSync('invertLy', false) as boolean) === true;
    cfg.invertRx = (p.getSync('invertRx', false) as boolean) === true;
    cfg.invertRy = (p.getSync('invertRy', false) as boolean) === true;
    const ah: string = p.getSync('autoHideVirtualPad', 'dim') as string;
    if (ah === 'dim' || ah === 'hide' || ah === 'keep') cfg.autoHideVirtualPad = ah;
    const cbRaw: string = p.getSync('customBindings', '') as string;
    if (typeof cbRaw === 'string') cfg.customBindings = parseNumberRecord(cbRaw);
    const psRaw: string = p.getSync('playerSlots', '') as string;
    if (typeof psRaw === 'string') cfg.playerSlots = parseNumberRecord(psRaw);
  } catch (_e) {
    // fall back to defaults
  }
  return cfg;
}

export async function saveControllerConfig(ctx: common.Context, cfg: ControllerConfig): Promise<void> {
  try {
    const p: preferences.Preferences = await preferences.getPreferences(ctx, PREF_CONTROLLER);
    p.putSync('faceLayout', cfg.faceLayout);
    p.putSync('physDeadzone', cfg.physDeadzone);
    p.putSync('triggerThreshold', cfg.triggerThreshold);
    p.putSync('invertLx', cfg.invertLx);
    p.putSync('invertLy', cfg.invertLy);
    p.putSync('invertRx', cfg.invertRx);
    p.putSync('invertRy', cfg.invertRy);
    p.putSync('autoHideVirtualPad', cfg.autoHideVirtualPad);
    p.putSync('customBindings', JSON.stringify(cfg.customBindings));
    p.putSync('playerSlots', JSON.stringify(cfg.playerSlots));
    await p.flush();
  } catch (_e) {
    // best effort
  }
}

/** Effective OHOS keyCode bound to a Switch action id, honoring customBindings and faceLayout. */
export function effectiveKeyCodeForAction(actionId: string, cfg: ControllerConfig): number {
  const custom: number | undefined = cfg.customBindings[actionId];
  if (typeof custom === 'number' && custom > 0) return custom;
  if (cfg.faceLayout === 'xbox') {
    if (actionId === 'A') return 2302; // Xbox B (right) -> Switch A
    if (actionId === 'B') return 2301; // Xbox A (bottom) -> Switch B
    if (actionId === 'X') return 2305; // Xbox Y (top) -> Switch X
    if (actionId === 'Y') return 2304; // Xbox X (left) -> Switch Y
  }
  for (let i = 0; i < SWITCH_ACTIONS.length; i++) {
    if (SWITCH_ACTIONS[i].id === actionId) return SWITCH_ACTIONS[i].defaultCode;
  }
  return 0;
}

/** Returns true if this OHOS keyCode is bound to the quick-menu action. */
export function isMenuKeyCode(code: number, cfg: ControllerConfig): boolean {
  return code > 0 && code === effectiveKeyCodeForAction('Menu', cfg);
}

/** Resolve an OHOS keyCode to Switch NpadButton bitmask, honoring custom bindings & face layout. */
export function resolvePadButtonBit(code: number, cfg: ControllerConfig): number {
  if (code <= 0) return 0;
  for (let i = 0; i < SWITCH_ACTIONS.length; i++) {
    const act: SwitchActionDef = SWITCH_ACTIONS[i];
    if (act.isMenu || act.bit === 0) continue;
    if (effectiveKeyCodeForAction(act.id, cfg) === code) {
      return act.bit;
    }
  }
  return 0;
}

/** Scale a normalized physical stick axis (-1..1) with deadzone and optional inversion to ±32767. */
export function scalePhysicalAxis(val: number, deadzone: number, invert: boolean): number {
  const v: number = invert ? -val : val;
  const dz: number = clampNum(deadzone, 0.02, 0.30, 0.10);
  const av: number = Math.abs(v);
  if (av <= dz) return 0;
  const scaled: number = Math.min(1.0, (av - dz) / Math.max(0.1, 1.0 - dz));
  return Math.round((v < 0 ? -scaled : scaled) * DM_STICK_MAX_VAL);
}

/** Human-readable name for common OHOS gamepad / d-pad keyCodes. */
export function keyCodeName(code: number): string {
  switch (code) {
    case 2301: return 'BTN_A (2301)';
    case 2302: return 'BTN_B (2302)';
    case 2303: return 'BTN_C (2303)';
    case 2304: return 'BTN_X (2304)';
    case 2305: return 'BTN_Y (2305)';
    case 2306: return 'BTN_Z (2306)';
    case 2307: return 'L1 (2307)';
    case 2308: return 'R1 (2308)';
    case 2309: return 'L2 (2309)';
    case 2310: return 'R2 (2310)';
    case 2311: return 'SELECT (2311)';
    case 2312: return 'START (2312)';
    case 2313: return 'HOME / MODE (2313)';
    case 2314: return 'L3 (2314)';
    case 2315: return 'R3 (2315)';
    case 2012: return 'DPAD_UP (2012)';
    case 2013: return 'DPAD_DOWN (2013)';
    case 2014: return 'DPAD_LEFT (2014)';
    case 2015: return 'DPAD_RIGHT (2015)';
    default: return code > 0 ? `KEY_${code}` : '未绑定';
  }
}

/**
 * List all connected input devices and assign player slots (0..3 for P1..P4, -1 = disabled)
 * to gamepad devices based on saved preferences or automatic order.
 */
export async function listManagedDevices(cfg: ControllerConfig): Promise<ManagedPadDevice[]> {
  const out: ManagedPadDevice[] = [];
  const usedSlots: Set<number> = new Set<number>();
  try {
    const ids: number[] = await inputDevice.getDeviceIds();
    for (let i = 0; i < ids.length; i++) {
      const id: number = ids[i];
      try {
        const d: inputDevice.InputDeviceData = await inputDevice.getDevice(id);
        const srcs: string[] = (d.sources ?? []).map((s: string): string => s);
        const isPad: boolean = srcs.indexOf('joystick') >= 0;
        const name: string = d.name ?? `device ${id}`;
        let slot: number = -1;
        if (isPad) {
          const saved: number | undefined = cfg.playerSlots[name];
          if (typeof saved === 'number' && saved >= -1 && saved <= 3) {
            slot = saved;
            if (slot >= 0) usedSlots.add(slot);
          }
        }
        out.push({
          id: id,
          name: name,
          sources: srcs.join(', '),
          isPad: isPad,
          slot: slot
        });
      } catch (_e) {
        // device disconnected mid-enumeration
      }
    }
  } catch (_e) {
    // inputDevice unavailable
  }
  out.sort((a: ManagedPadDevice, b: ManagedPadDevice): number => a.id - b.id);

  // Auto-assign first free slot (0..3) to any gamepad without a saved slot preference
  for (let i = 0; i < out.length; i++) {
    const dev: ManagedPadDevice = out[i];
    if (!dev.isPad) continue;
    if (cfg.playerSlots[dev.name] !== undefined) continue;
    let assigned: number = -1;
    for (let s = 0; s < 4; s++) {
      if (!usedSlots.has(s)) {
        assigned = s;
        usedSlots.add(s);
        break;
      }
    }
    dev.slot = assigned;
  }
  return out;
}

/** Compute the connected-players bitmask (bit p => P(p+1) has a physical pad) for dmhost.setPadPlayers(). */
export function computePlayersMask(devices: ManagedPadDevice[]): number {
  let mask: number = 0;
  for (let i = 0; i < devices.length; i++) {
    const d: ManagedPadDevice = devices[i];
    if (d.isPad && d.slot >= 0 && d.slot < 8) {
      mask |= (1 << d.slot);
    }
  }
  return mask;
}

/** Build a deviceId -> playerSlot map (0..3, -1 disabled) for fast lookup on every KeyEvent/AxisEvent. */
export function buildDeviceSlotMap(devices: ManagedPadDevice[]): Map<number, number> {
  const m: Map<number, number> = new Map<number, number>();
  for (let i = 0; i < devices.length; i++) {
    const d: ManagedPadDevice = devices[i];
    if (d.isPad) {
      m.set(d.id, d.slot);
    }
  }
  return m;
}

/** Count how many physical gamepads are currently connected (excluding disabled ones if activeOnly). */
export function countGamepads(devices: ManagedPadDevice[], activeOnly: boolean = false): number {
  let n: number = 0;
  for (let i = 0; i < devices.length; i++) {
    if (devices[i].isPad && (!activeOnly || devices[i].slot >= 0)) n++;
  }
  return n;
}

/** Return the list of default PadKeyMap entries (re-exported for convenience). */
export function defaultPadKeyMaps(): PadKeyMap[] {
  return PAD_KEY_CANDIDATES;
}
