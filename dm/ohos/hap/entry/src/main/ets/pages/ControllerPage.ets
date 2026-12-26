/*
 * ControllerPage.ets - Dedicated Controller Management page:
 *  - Connected gamepad list with hot-plug listener and P1..P4 / Disabled slot assignment
 *  - Nintendo vs Xbox face-button layout preset + virtual-pad auto-hide policy
 *  - Physical stick deadzone, analog trigger threshold, and stick axis inversion
 *  - Per-button custom remapping with live key capture and one-tap reset
 *  - Interactive real-time gamepad tester (dual stick canvas, trigger bars, button matrix, raw probe)
 */

import { router } from '@kit.ArkUI';
import { common } from '@kit.AbilityKit';
import { inputDevice } from '@kit.InputKit';
import { Bg, Surface, Control, Text as TextToken, Semantic, Space, Font, Radius, Size, Z } from '../theme/Tokens';
import {
  ControllerConfig,
  ManagedPadDevice,
  SwitchActionDef,
  SWITCH_ACTIONS,
  FaceLayoutMode,
  AutoHidePadMode,
  defaultControllerConfig,
  cloneControllerConfig,
  loadControllerConfig,
  saveControllerConfig,
  effectiveKeyCodeForAction,
  resolvePadButtonBit,
  scalePhysicalAxis,
  keyCodeName,
  listManagedDevices,
  countGamepads
} from '../common/ControllerManager';

@Entry
@Component
export struct ControllerPage {
  @State cfg: ControllerConfig = defaultControllerConfig();
  @State devices: ManagedPadDevice[] = [];
  @State padCount: number = 0;
  @State showAllDevices: boolean = false;
  @State group: number = 0;
  @State landscape: boolean = true;
  @State toast: string = '';

  // Remapping capture state
  @State capturingActionId: string = '';
  @State capturingActionLabel: string = '';

  // Live tester state
  @State liveButtons: number = 0;
  @State liveHatBits: number = 0;
  @State liveTrigBits: number = 0;
  @State liveLx: number = 0;
  @State liveLy: number = 0;
  @State liveRx: number = 0;
  @State liveRy: number = 0;
  @State liveZlVal: number = 0;
  @State liveZrVal: number = 0;
  @State lastRawEvent: string = '尚未收到手柄输入，请按任意键或推动摇杆';

  private toastTimer: number = -1;
  private contentScroller: Scroller = new Scroller();
  private deviceChangeCb?: Callback<inputDevice.DeviceListener>;
  private lsCtx: CanvasRenderingContext2D = new CanvasRenderingContext2D(new RenderingContextSettings(true));
  private rsCtx: CanvasRenderingContext2D = new CanvasRenderingContext2D(new RenderingContextSettings(true));

  aboutToAppear(): void {
    this.initData();
    try {
      this.deviceChangeCb = (ev: inputDevice.DeviceListener) => {
        this.refreshDevices();
        if (ev.type === 'add') {
          this.showToast(`检测到新输入设备 (#${ev.deviceId})`);
        } else if (ev.type === 'remove') {
          this.liveButtons = 0;
          this.liveHatBits = 0;
          this.liveTrigBits = 0;
          this.liveLx = 0;
          this.liveLy = 0;
          this.liveRx = 0;
          this.liveRy = 0;
          this.liveZlVal = 0;
          this.liveZrVal = 0;
          this.drawStickCanvases();
          this.showToast(`输入设备已断开 (#${ev.deviceId})`);
        }
      };
      inputDevice.on('change', this.deviceChangeCb);
    } catch (_e) {
      // inputDevice listener unavailable
    }
    this.requestRootFocus();
  }

  aboutToDisappear(): void {
    if (this.toastTimer !== -1) {
      clearTimeout(this.toastTimer);
      this.toastTimer = -1;
    }
    if (this.deviceChangeCb !== undefined) {
      try { inputDevice.off('change', this.deviceChangeCb); } catch (_e) {}
      this.deviceChangeCb = undefined;
    }
  }

  onBackPress(): boolean {
    if (this.capturingActionId.length > 0) {
      this.capturingActionId = '';
      this.capturingActionLabel = '';
      this.showToast('已取消按键录制');
      return true;
    }
    return false;
  }

  private requestRootFocus(): void {
    try {
      this.getUIContext().getFocusController().requestFocus('ctrl_mgr_root');
    } catch (_e) {}
  }

  private async initData(): Promise<void> {
    const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
    if (!ctx) return;
    const loaded: ControllerConfig = await loadControllerConfig(ctx);
    this.cfg = loaded;
    await this.refreshDevices();
  }

  private async refreshDevices(): Promise<void> {
    const list: ManagedPadDevice[] = await listManagedDevices(this.cfg);
    this.devices = list;
    this.padCount = countGamepads(list, false);
  }

  private persistConfig(next: ControllerConfig, toastMsg?: string): void {
    this.cfg = next;
    const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
    if (ctx) {
      saveControllerConfig(ctx, next);
    }
    if (toastMsg !== undefined && toastMsg.length > 0) {
      this.showToast(toastMsg);
    }
  }

  private showToast(msg: string): void {
    this.toast = msg;
    if (this.toastTimer !== -1) clearTimeout(this.toastTimer);
    this.toastTimer = setTimeout(() => {
      this.toast = '';
      this.toastTimer = -1;
    }, 2600);
  }

  private setFaceLayout(mode: FaceLayoutMode): void {
    const next: ControllerConfig = cloneControllerConfig(this.cfg);
    next.faceLayout = mode;
    this.persistConfig(next, mode === 'xbox' ? '已切换为 Xbox / 通用互换布局 (A↔B, X↔Y)' : '已切换为任天堂标准布局');
  }

  private setAutoHide(mode: AutoHidePadMode): void {
    const next: ControllerConfig = cloneControllerConfig(this.cfg);
    next.autoHideVirtualPad = mode;
    this.persistConfig(next);
  }

  private stepDeadzone(delta: number): void {
    const next: ControllerConfig = cloneControllerConfig(this.cfg);
    next.physDeadzone = Math.min(0.30, Math.max(0.02, Math.round((next.physDeadzone + delta) * 100) / 100));
    this.persistConfig(next);
    this.drawStickCanvases();
  }

  private stepTrigger(delta: number): void {
    const next: ControllerConfig = cloneControllerConfig(this.cfg);
    next.triggerThreshold = Math.min(0.80, Math.max(0.05, Math.round((next.triggerThreshold + delta) * 100) / 100));
    this.persistConfig(next);
  }

  private toggleInvert(axis: string, on: boolean): void {
    const next: ControllerConfig = cloneControllerConfig(this.cfg);
    if (axis === 'lx') next.invertLx = on;
    else if (axis === 'ly') next.invertLy = on;
    else if (axis === 'rx') next.invertRx = on;
    else if (axis === 'ry') next.invertRy = on;
    this.persistConfig(next);
  }

  private assignSlot(devName: string, slot: number): void {
    const next: ControllerConfig = cloneControllerConfig(this.cfg);
    next.playerSlots[devName] = slot;
    this.persistConfig(next, slot >= 0 ? `已将「${devName}」分配至 P${slot + 1}` : `已禁用「${devName}」`);
    this.refreshDevices();
  }

  private startCapture(act: SwitchActionDef): void {
    this.capturingActionId = act.id;
    this.capturingActionLabel = act.label;
    this.requestRootFocus();
  }

  private resetAllBindings(): void {
    const next: ControllerConfig = cloneControllerConfig(this.cfg);
    next.customBindings = {};
    this.persistConfig(next, '已恢复所有按键为默认映射');
  }

  private clearSingleBinding(actionId: string): void {
    const next: ControllerConfig = cloneControllerConfig(this.cfg);
    const updated: Record<string, number> = {};
    const keys: string[] = Object.keys(next.customBindings);
    for (let i = 0; i < keys.length; i++) {
      if (keys[i] !== actionId) updated[keys[i]] = next.customBindings[keys[i]];
    }
    next.customBindings = updated;
    this.persistConfig(next, '已恢复该按键默认映射');
  }

  private onKeyInput(event: KeyEvent): void {
    const code: number = event.keyCode;
    const down: boolean = event.type === KeyType.Down;

    // Key capture mode for remapping
    if (this.capturingActionId.length > 0) {
      if (!down) return;
      if (code === 1 || code === 2) {
        // Esc / Back cancels capture
        this.capturingActionId = '';
        this.capturingActionLabel = '';
        this.showToast('已取消按键录制');
        return;
      }
      const next: ControllerConfig = cloneControllerConfig(this.cfg);
      next.customBindings[this.capturingActionId] = code;
      const lbl: string = this.capturingActionLabel;
      this.capturingActionId = '';
      this.capturingActionLabel = '';
      this.persistConfig(next, `已将「${lbl}」绑定为 ${keyCodeName(code)}`);
      return;
    }

    // Live tester tracking
    this.lastRawEvent = `KeyEvent: ${keyCodeName(code)} ${down ? '按下' : '抬起'} (dev #${event.deviceId})`;
    const bit: number = resolvePadButtonBit(code, this.cfg);
    if (bit !== 0) {
      this.liveButtons = down ? (this.liveButtons | bit) : (this.liveButtons & ~bit);
    }
  }

  private onAxisInput(event: FocusAxisEvent): void {
    let lastInfo: string = '';
    event.axisMap.forEach((val: number, axis: AxisModel) => {
      switch (axis) {
        case AxisModel.ABS_X:
          this.liveLx = scalePhysicalAxis(val, this.cfg.physDeadzone, this.cfg.invertLx);
          lastInfo = `ABS_X=${val.toFixed(2)}`;
          break;
        case AxisModel.ABS_Y:
          this.liveLy = scalePhysicalAxis(-val, this.cfg.physDeadzone, this.cfg.invertLy);
          lastInfo = `ABS_Y=${val.toFixed(2)}`;
          break;
        case AxisModel.ABS_Z:
          this.liveRx = scalePhysicalAxis(val, this.cfg.physDeadzone, this.cfg.invertRx);
          lastInfo = `ABS_Z=${val.toFixed(2)}`;
          break;
        case AxisModel.ABS_RZ:
          this.liveRy = scalePhysicalAxis(-val, this.cfg.physDeadzone, this.cfg.invertRy);
          lastInfo = `ABS_RZ=${val.toFixed(2)}`;
          break;
        case AxisModel.ABS_HAT0X:
          this.liveHatBits &= ~((1 << 12) | (1 << 14));
          if (val < -0.5) this.liveHatBits |= (1 << 12);
          else if (val > 0.5) this.liveHatBits |= (1 << 14);
          lastInfo = `HAT0X=${val.toFixed(1)}`;
          break;
        case AxisModel.ABS_HAT0Y:
          this.liveHatBits &= ~((1 << 13) | (1 << 15));
          if (val < -0.5) this.liveHatBits |= (1 << 13);
          else if (val > 0.5) this.liveHatBits |= (1 << 15);
          lastInfo = `HAT0Y=${val.toFixed(1)}`;
          break;
        case AxisModel.ABS_BRAKE:
          this.liveZlVal = Math.max(0, Math.min(1, val));
          if (val > this.cfg.triggerThreshold) this.liveTrigBits |= (1 << 8);
          else this.liveTrigBits &= ~(1 << 8);
          lastInfo = `BRAKE(ZL)=${val.toFixed(2)}`;
          break;
        case AxisModel.ABS_GAS:
          this.liveZrVal = Math.max(0, Math.min(1, val));
          if (val > this.cfg.triggerThreshold) this.liveTrigBits |= (1 << 9);
          else this.liveTrigBits &= ~(1 << 9);
          lastInfo = `GAS(ZR)=${val.toFixed(2)}`;
          break;
        default:
          break;
      }
    });
    if (lastInfo.length > 0) {
      this.lastRawEvent = `AxisEvent: ${lastInfo}`;
    }
    this.drawStickCanvases();
  }

  private drawOneStick(c: CanvasRenderingContext2D, sx: number, sy: number, activeColor: string): void {
    const w: number = c.width;
    const h: number = c.height;
    if (w <= 0 || h <= 0) return;
    c.clearRect(0, 0, w, h);
    const cx: number = w / 2;
    const cy: number = h / 2;
    const r: number = Math.min(cx, cy) - 8;

    // Outer track ring
    c.beginPath();
    c.arc(cx, cy, r, 0, Math.PI * 2);
    c.fillStyle = 'rgba(15,23,42,0.85)';
    c.fill();
    c.strokeStyle = 'rgba(255,255,255,0.18)';
    c.lineWidth = 1.5;
    c.stroke();

    // Deadzone ring
    c.beginPath();
    c.arc(cx, cy, r * this.cfg.physDeadzone, 0, Math.PI * 2);
    c.strokeStyle = 'rgba(245,158,11,0.45)';
    c.lineWidth = 1;
    c.stroke();

    // Crosshair
    c.beginPath();
    c.moveTo(cx - r, cy);
    c.lineTo(cx + r, cy);
    c.moveTo(cx, cy - r);
    c.lineTo(cx, cy + r);
    c.strokeStyle = 'rgba(255,255,255,0.08)';
    c.lineWidth = 1;
    c.stroke();

    // Current stick dot (sy is +up in Switch coords, canvas is +down)
    const nx: number = sx / 32767;
    const ny: number = -sy / 32767;
    const px: number = cx + nx * (r - 6);
    const py: number = cy + ny * (r - 6);
    const deflected: boolean = Math.abs(sx) > 0 || Math.abs(sy) > 0;

    if (deflected) {
      c.beginPath();
      c.moveTo(cx, cy);
      c.lineTo(px, py);
      c.strokeStyle = activeColor;
      c.lineWidth = 2;
      c.stroke();
    }

    c.beginPath();
    c.arc(px, py, 7, 0, Math.PI * 2);
    c.fillStyle = deflected ? activeColor : 'rgba(148,163,184,0.8)';
    c.fill();
  }

  private drawStickCanvases(): void {
    this.drawOneStick(this.lsCtx, this.liveLx, this.liveLy, Semantic.accent);
    this.drawOneStick(this.rsCtx, this.liveRx, this.liveRy, Semantic.coral);
  }

  private isBitActive(bit: number): boolean {
    return ((this.liveButtons | this.liveHatBits | this.liveTrigBits) & bit) !== 0;
  }

  private customBindingCount(): number {
    return Object.keys(this.cfg.customBindings).length;
  }

  @Builder
  heading(text: string) {
    Text(text)
      .fontSize(Font.title)
      .fontWeight(FontWeight.Bold)
      .fontColor(TextToken.primary)
      .width('100%')
      .textAlign(TextAlign.Start)
      .margin({ top: Space.s4, bottom: Space.s2 })
  }

  @Builder
  railTab(idx: number, label: string, badge: string) {
    Button() {
      Row() {
        Text(label)
          .fontSize(Font.label)
          .fontWeight(this.group === idx ? FontWeight.Bold : FontWeight.Regular)
          .fontColor(this.group === idx ? '#FFFFFF' : TextToken.secondary)
        Blank()
        if (badge.length > 0) {
          Text(badge)
            .fontSize(Font.micro)
            .fontColor(this.group === idx ? '#E2E8F0' : TextToken.tertiary)
        }
      }
      .width('100%')
      .padding({ left: Space.s3, right: Space.s3 })
    }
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
      this.requestRootFocus();
    })
  }

  @Builder
  stepRow(label: string, desc: string, value: string, onMinus: () => void, onPlus: () => void) {
    Row({ space: Space.s3 }) {
      Column({ space: 2 }) {
        Text(label)
          .fontSize(Font.label)
          .fontColor(TextToken.primary)
        Text(desc)
          .fontSize(Font.caption)
          .fontColor(TextToken.tertiary)
      }
      .layoutWeight(1)
      .alignItems(HorizontalAlign.Start)

      Button('−')
        .fontSize(Font.body)
        .fontColor(TextToken.primary)
        .backgroundColor('rgba(255,255,255,0.09)')
        .borderRadius(Radius.full)
        .width(38)
        .height(34)
        .onClick(onMinus)
      Text(value)
        .fontSize(Font.label)
        .fontWeight(FontWeight.Medium)
        .fontColor(TextToken.primary)
        .width(56)
        .textAlign(TextAlign.Center)
      Button('+')
        .fontSize(Font.body)
        .fontColor(TextToken.primary)
        .backgroundColor('rgba(255,255,255,0.09)')
        .borderRadius(Radius.full)
        .width(38)
        .height(34)
        .onClick(onPlus)
    }
    .width('100%')
    .padding({ top: Space.s2, bottom: Space.s2 })
  }

  @Builder
  slotChip(devName: string, currentSlot: number, targetSlot: number, label: string) {
    Button(label)
      .height(28)
      .fontSize(Font.caption)
      .fontWeight(currentSlot === targetSlot ? FontWeight.Bold : FontWeight.Regular)
      .fontColor(currentSlot === targetSlot
        ? (targetSlot < 0 ? '#FFE4E6' : '#05070B')
        : TextToken.secondary)
      .backgroundColor(currentSlot === targetSlot
        ? (targetSlot < 0 ? 'rgba(244,63,94,0.32)' : '#F8FAFC')
        : 'rgba(255,255,255,0.06)')
      .border({
        width: 1,
        color: currentSlot === targetSlot && targetSlot < 0 ? 'rgba(251,113,133,0.44)' : 'rgba(255,255,255,0.08)',
        radius: Radius.full
      })
      .borderRadius(Radius.full)
      .padding({ left: 11, right: 11 })
      .onClick(() => this.assignSlot(devName, targetSlot))
  }

  @Builder
  testChip(label: string, bit: number) {
    Text(label)
      .fontSize(Font.caption)
      .fontWeight(this.isBitActive(bit) ? FontWeight.Bold : FontWeight.Medium)
      .fontColor(this.isBitActive(bit) ? '#05070B' : TextToken.secondary)
      .backgroundColor(this.isBitActive(bit) ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
      .border({
        width: 1,
        color: this.isBitActive(bit) ? '#FFFFFF' : 'rgba(255,255,255,0.09)',
        radius: Radius.full
      })
      .borderRadius(Radius.full)
      .padding({ left: 12, right: 12, top: 5, bottom: 5 })
      .margin({ right: 6, bottom: 6 })
      .textAlign(TextAlign.Center)
  }

  build() {
    Stack() {
      Column()
        .width('100%')
        .height('100%')
        .radialGradient({
          center: ['20%', '0%'],
          radius: '90%',
          colors: [['rgba(56,189,248,0.09)', 0.0], ['rgba(8,12,20,0.0)', 1.0]]
        })

      Column() {
        // ---- Frosted Top Bar ----
        Row({ space: Space.s3 }) {
          Button('← 返回')
            .fontSize(Font.label)
            .padding({ left: 14, right: 14 })
            .fontColor(TextToken.secondary)
            .backgroundColor(Control.pillBg)
            .border({ width: 1, color: Control.pillBorder, radius: Radius.full })
            .borderRadius(Radius.full)
            .height(34)
            .onClick(() => router.back())

          Text('手柄管理')
            .fontSize(Font.title)
            .fontWeight(FontWeight.Bold)
            .fontColor(TextToken.primary)

          Row({ space: 6 }) {
            Circle({ width: 7, height: 7 })
              .fill(this.padCount > 0 ? Semantic.success : TextToken.tertiary)
            Text(this.padCount > 0 ? `已连接 ${this.padCount} 个手柄` : '未连接手柄')
              .fontSize(Font.caption)
              .fontColor(this.padCount > 0 ? Semantic.success : TextToken.secondary)
          }
          .padding({ left: 10, right: 12, top: 5, bottom: 5 })
          .backgroundColor(this.padCount > 0 ? Semantic.successSoft : Control.pillBg)
          .border({
            width: 1,
            color: this.padCount > 0 ? Semantic.success : Control.pillBorder,
            radius: Radius.full
          })
          .borderRadius(Radius.full)

          Blank()

          Button('刷新设备')
            .fontSize(Font.caption)
            .fontColor(TextToken.primary)
            .backgroundColor(Control.pillBg)
            .border({ width: 1, color: Control.pillBorder, radius: Radius.full })
            .borderRadius(Radius.full)
            .height(32)
            .padding({ left: 14, right: 14 })
            .onClick(() => {
              this.refreshDevices();
              this.showToast('已刷新输入设备列表');
            })
        }
        .width('100%')
        .height(Size.topBar)
        .padding({ left: Space.s6, right: Space.s6 })
        .backgroundColor(Surface.glassBar)
        .backgroundBlurStyle(BlurStyle.Thin, { colorMode: ThemeColorMode.DARK })
        .border({ width: { bottom: 1 }, color: Surface.hairlineSoft })

        // ---- Body ----
        Row() {
          if (this.landscape) {
            Column({ space: Space.s2 }) {
              this.railTab(0, '已连接手柄', this.padCount > 0 ? `${this.padCount}` : '')
              this.railTab(1, '布局与灵敏度', this.cfg.faceLayout === 'xbox' ? 'Xbox' : 'NS')
              this.railTab(2, '按键重映射', this.customBindingCount() > 0 ? `${this.customBindingCount()}` : '')
              this.railTab(3, '实时按键测试', '')
            }
            .width(196)
            .height('100%')
            .padding({ left: Space.s5, right: Space.s3, top: Space.s4 })
            .border({ width: { right: 1 }, color: Surface.hairlineSoft })
          }

          Scroll(this.contentScroller) {
            Column({ space: Space.s3 }) {
              // ============ Group 0: Connected Gamepads ============
              if (!this.landscape || this.group === 0) {
                this.heading('已连接手柄与玩家槽位')

                if (this.padCount === 0) {
                  Column({ space: Space.s2 }) {
                    Text('当前未检测到外接手柄')
                      .fontSize(Font.body)
                      .fontWeight(FontWeight.Medium)
                      .fontColor(TextToken.primary)
                    Text('请先在系统设置中通过蓝牙配对（或使用 USB OTG 连接）Switch Pro、Xbox、PlayStation 或通用蓝牙手柄。连接后页面会自动识别并分配玩家槽位。')
                      .fontSize(Font.caption)
                      .fontColor(TextToken.secondary)
                      .lineHeight(Font.captionLine + 2)
                  }
                  .width('100%')
                  .padding(Space.s4)
                  .backgroundColor(Control.cardBg)
                  .border({ width: 1, color: Control.cardBorder, radius: Radius.md })
                  .borderRadius(Radius.md)
                  .alignItems(HorizontalAlign.Start)
                } else {
                  ForEach(this.devices.filter((d: ManagedPadDevice): boolean => d.isPad), (dev: ManagedPadDevice) => {
                    Column({ space: Space.s3 }) {
                      Row({ space: Space.s2 }) {
                        Circle({ width: 8, height: 8 })
                          .fill(dev.slot >= 0 ? Semantic.success : TextToken.tertiary)
                        Column({ space: 2 }) {
                          Text(dev.name)
                            .fontSize(Font.body)
                            .fontWeight(FontWeight.Bold)
                            .fontColor(TextToken.primary)
                          Text(`设备 #${dev.id} · ${dev.sources}`)
                            .fontSize(Font.caption)
                            .fontColor(TextToken.tertiary)
                        }
                        .layoutWeight(1)
                        .alignItems(HorizontalAlign.Start)

                        Text(dev.slot >= 0 ? `玩家 ${dev.slot + 1}` : '已禁用')
                          .fontSize(Font.caption)
                          .fontWeight(FontWeight.Bold)
                          .fontColor(dev.slot >= 0 ? '#E2E8F0' : '#FDA4AF')
                          .padding({ left: 10, right: 10, top: 4, bottom: 4 })
                          .backgroundColor(dev.slot >= 0 ? 'rgba(255,255,255,0.10)' : 'rgba(244,63,94,0.18)')
                          .border({
                            width: 1,
                            color: dev.slot >= 0 ? 'rgba(255,255,255,0.16)' : 'rgba(251,113,133,0.34)',
                            radius: Radius.full
                          })
                          .borderRadius(Radius.full)
                      }
                      .width('100%')

                      Row({ space: Space.s2 }) {
                        Text('分配槽位')
                          .fontSize(Font.caption)
                          .fontColor(TextToken.secondary)
                        Blank()
                        this.slotChip(dev.name, dev.slot, 0, 'P1')
                        this.slotChip(dev.name, dev.slot, 1, 'P2')
                        this.slotChip(dev.name, dev.slot, 2, 'P3')
                        this.slotChip(dev.name, dev.slot, 3, 'P4')
                        this.slotChip(dev.name, dev.slot, -1, '禁用')
                      }
                      .width('100%')
                    }
                    .width('100%')
                    .padding(Space.s4)
                    .backgroundColor(Control.cardBg)
                    .border({ width: 1, color: Control.cardBorder, radius: Radius.md })
                    .borderRadius(Radius.md)
                  }, (dev: ManagedPadDevice) => `${dev.id}_${dev.slot}`)
                }

                // Expandable raw system input device list (replaces hidden 3-tap probe)
                Column({ space: Space.s2 }) {
                  Row() {
                    Text(`系统全部输入设备 (${this.devices.length})`)
                      .fontSize(Font.label)
                      .fontColor(TextToken.secondary)
                    Blank()
                    Button(this.showAllDevices ? '收起' : '展开查看')
                      .fontSize(Font.caption)
                      .fontColor(TextToken.secondary)
                      .backgroundColor('rgba(255,255,255,0.07)')
                      .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
                      .borderRadius(Radius.full)
                      .height(28)
                      .padding({ left: 12, right: 12 })
                      .onClick(() => { this.showAllDevices = !this.showAllDevices; })
                  }
                  .width('100%')

                  if (this.showAllDevices) {
                    Column({ space: 4 }) {
                      ForEach(this.devices, (d: ManagedPadDevice) => {
                        Row() {
                          Text(`#${d.id} ${d.name}`)
                            .fontSize(Font.caption)
                            .fontColor(d.isPad ? Semantic.success : TextToken.primary)
                            .layoutWeight(1)
                            .maxLines(1)
                            .textOverflow({ overflow: TextOverflow.Ellipsis })
                          Text(d.sources.length > 0 ? d.sources : 'unknown')
                            .fontSize(Font.micro)
                            .fontColor(TextToken.tertiary)
                        }
                        .width('100%')
                      }, (d: ManagedPadDevice) => `raw_${d.id}`)
                    }
                    .width('100%')
                    .padding(Space.s3)
                    .backgroundColor(Bg.card)
                    .borderRadius(Radius.sm)
                  }
                }
                .width('100%')
                .padding(Space.s3)
                .backgroundColor(Control.cardBgMuted)
                .border({ width: 1, color: Surface.hairlineSoft, radius: Radius.md })
                .borderRadius(Radius.md)
              }

              // ============ Group 1: Layout & Sensitivity ============
              if (!this.landscape || this.group === 1) {
                this.heading('布局与灵敏度')

                // Face button layout card
                Column({ space: Space.s3 }) {
                  Row() {
                    Column({ space: 2 }) {
                      Text('按键布局预设')
                        .fontSize(Font.label)
                        .fontWeight(FontWeight.Medium)
                        .fontColor(TextToken.primary)
                      Text(this.cfg.faceLayout === 'xbox'
                        ? 'Xbox / 通用手柄：互换 A↔B 与 X↔Y，按手柄印字位置匹配 Switch 确认/取消'
                        : '任天堂标准：右侧为 A、下方为 B、上方为 X、左侧为 Y')
                        .fontSize(Font.caption)
                        .fontColor(TextToken.tertiary)
                    }
                    .layoutWeight(1)
                    .alignItems(HorizontalAlign.Start)
                  }
                  .width('100%')

                  Row({ space: Space.s2 }) {
                    Button('任天堂标准 (Switch)')
                      .layoutWeight(1)
                      .height(36)
                      .fontSize(Font.caption)
                      .fontWeight(this.cfg.faceLayout === 'nintendo' ? FontWeight.Bold : FontWeight.Regular)
                      .fontColor(this.cfg.faceLayout === 'nintendo' ? '#05070B' : TextToken.secondary)
                      .backgroundColor(this.cfg.faceLayout === 'nintendo' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                      .borderRadius(Radius.full)
                      .onClick(() => this.setFaceLayout('nintendo'))

                    Button('Xbox / 通用互换')
                      .layoutWeight(1)
                      .height(36)
                      .fontSize(Font.caption)
                      .fontWeight(this.cfg.faceLayout === 'xbox' ? FontWeight.Bold : FontWeight.Regular)
                      .fontColor(this.cfg.faceLayout === 'xbox' ? '#05070B' : TextToken.secondary)
                      .backgroundColor(this.cfg.faceLayout === 'xbox' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                      .borderRadius(Radius.full)
                      .onClick(() => this.setFaceLayout('xbox'))
                  }
                  .width('100%')

                  // Visual face-button diamond summary
                  Row({ space: Space.s4 }) {
                    Text(`上: ${this.cfg.faceLayout === 'xbox' ? 'Y → Switch X' : 'X → Switch X'}`)
                      .fontSize(Font.micro).fontColor(TextToken.secondary)
                    Text(`右: ${this.cfg.faceLayout === 'xbox' ? 'B → Switch A' : 'A → Switch A'}`)
                      .fontSize(Font.micro).fontColor(Semantic.accent)
                    Text(`下: ${this.cfg.faceLayout === 'xbox' ? 'A → Switch B' : 'B → Switch B'}`)
                      .fontSize(Font.micro).fontColor(Semantic.coral)
                    Text(`左: ${this.cfg.faceLayout === 'xbox' ? 'X → Switch Y' : 'Y → Switch Y'}`)
                      .fontSize(Font.micro).fontColor(TextToken.secondary)
                  }
                  .width('100%')
                  .justifyContent(FlexAlign.SpaceBetween)
                  .padding({ left: Space.s2, right: Space.s2, top: Space.s1 })
                }
                .width('100%')
                .padding(Space.s4)
                .backgroundColor(Control.cardBg)
                .border({ width: 1, color: Control.cardBorder, radius: Radius.md })
                .borderRadius(Radius.md)

                // Auto-hide virtual overlay card
                Column({ space: Space.s2 }) {
                  Text('使用外接手柄时虚拟按键显示')
                    .fontSize(Font.label)
                    .fontWeight(FontWeight.Medium)
                    .fontColor(TextToken.primary)
                    .width('100%')
                  Row({ space: Space.s2 }) {
                    Button('自动淡出')
                      .layoutWeight(1).height(34).fontSize(Font.caption)
                      .fontWeight(this.cfg.autoHideVirtualPad === 'dim' ? FontWeight.Bold : FontWeight.Regular)
                      .fontColor(this.cfg.autoHideVirtualPad === 'dim' ? '#05070B' : TextToken.secondary)
                      .backgroundColor(this.cfg.autoHideVirtualPad === 'dim' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                      .borderRadius(Radius.full)
                      .onClick(() => this.setAutoHide('dim'))
                    Button('完全隐藏')
                      .layoutWeight(1).height(34).fontSize(Font.caption)
                      .fontWeight(this.cfg.autoHideVirtualPad === 'hide' ? FontWeight.Bold : FontWeight.Regular)
                      .fontColor(this.cfg.autoHideVirtualPad === 'hide' ? '#05070B' : TextToken.secondary)
                      .backgroundColor(this.cfg.autoHideVirtualPad === 'hide' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                      .borderRadius(Radius.full)
                      .onClick(() => this.setAutoHide('hide'))
                    Button('保持显示')
                      .layoutWeight(1).height(34).fontSize(Font.caption)
                      .fontWeight(this.cfg.autoHideVirtualPad === 'keep' ? FontWeight.Bold : FontWeight.Regular)
                      .fontColor(this.cfg.autoHideVirtualPad === 'keep' ? '#05070B' : TextToken.secondary)
                      .backgroundColor(this.cfg.autoHideVirtualPad === 'keep' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                      .borderRadius(Radius.full)
                      .onClick(() => this.setAutoHide('keep'))
                  }
                  .width('100%')
                }
                .width('100%')
                .padding(Space.s4)
                .backgroundColor(Control.cardBg)
                .border({ width: 1, color: Control.cardBorder, radius: Radius.md })
                .borderRadius(Radius.md)

                // Deadzone, trigger & axis inversion card
                Column({ space: Space.s2 }) {
                  this.stepRow(
                    '物理摇杆死区',
                    '过滤老旧摇杆轻微漂移（默认 10%）',
                    `${Math.round(this.cfg.physDeadzone * 100)}%`,
                    () => this.stepDeadzone(-0.02),
                    () => this.stepDeadzone(0.02)
                  )
                  this.stepRow(
                    '扳机触发阈值 (ZL / ZR)',
                    '模拟扳机按下超过该比例即触发数字按键',
                    `${Math.round(this.cfg.triggerThreshold * 100)}%`,
                    () => this.stepTrigger(-0.05),
                    () => this.stepTrigger(0.05)
                  )

                  Divider().color(Surface.hairlineSoft).margin({ top: Space.s1, bottom: Space.s1 })

                  Row({ space: Space.s4 }) {
                    Row() {
                      Text('反转左摇杆 X').fontSize(Font.caption).fontColor(TextToken.secondary).layoutWeight(1)
                      Toggle({ type: ToggleType.Switch, isOn: this.cfg.invertLx })
                        .selectedColor(Semantic.success)
                        .onChange((v: boolean) => this.toggleInvert('lx', v))
                    }.layoutWeight(1)
                    Row() {
                      Text('反转左摇杆 Y').fontSize(Font.caption).fontColor(TextToken.secondary).layoutWeight(1)
                      Toggle({ type: ToggleType.Switch, isOn: this.cfg.invertLy })
                        .selectedColor(Semantic.success)
                        .onChange((v: boolean) => this.toggleInvert('ly', v))
                    }.layoutWeight(1)
                  }.width('100%')

                  Row({ space: Space.s4 }) {
                    Row() {
                      Text('反转右摇杆 X').fontSize(Font.caption).fontColor(TextToken.secondary).layoutWeight(1)
                      Toggle({ type: ToggleType.Switch, isOn: this.cfg.invertRx })
                        .selectedColor(Semantic.success)
                        .onChange((v: boolean) => this.toggleInvert('rx', v))
                    }.layoutWeight(1)
                    Row() {
                      Text('反转右摇杆 Y').fontSize(Font.caption).fontColor(TextToken.secondary).layoutWeight(1)
                      Toggle({ type: ToggleType.Switch, isOn: this.cfg.invertRy })
                        .selectedColor(Semantic.success)
                        .onChange((v: boolean) => this.toggleInvert('ry', v))
                    }.layoutWeight(1)
                  }.width('100%')
                }
                .width('100%')
                .padding(Space.s4)
                .backgroundColor(Control.cardBg)
                .border({ width: 1, color: Control.cardBorder, radius: Radius.md })
                .borderRadius(Radius.md)
              }

              // ============ Group 2: Button Remapping ============
              if (!this.landscape || this.group === 2) {
                Row() {
                  Text('按键重映射')
                    .fontSize(Font.title)
                    .fontWeight(FontWeight.Bold)
                    .fontColor(TextToken.primary)
                  Blank()
                  Button('恢复默认映射')
                    .fontSize(Font.caption)
                    .fontColor(this.customBindingCount() > 0 ? '#FFE4E6' : TextToken.tertiary)
                    .backgroundColor(this.customBindingCount() > 0 ? 'rgba(244,63,94,0.20)' : 'rgba(255,255,255,0.05)')
                    .border({
                      width: 1,
                      color: this.customBindingCount() > 0 ? 'rgba(251,113,133,0.40)' : 'rgba(255,255,255,0.10)',
                      radius: Radius.full
                    })
                    .borderRadius(Radius.full)
                    .height(30)
                    .padding({ left: 12, right: 12 })
                    .enabled(this.customBindingCount() > 0)
                    .onClick(() => this.resetAllBindings())
                }
                .width('100%')
                .margin({ top: Space.s4, bottom: Space.s1 })

                if (this.capturingActionId.length > 0) {
                  Row({ space: Space.s3 }) {
                    Text(`正在录制「${this.capturingActionLabel}」— 请按下手柄任意按键…`)
                      .fontSize(Font.label)
                      .fontWeight(FontWeight.Bold)
                      .fontColor('#FFFFFF')
                      .layoutWeight(1)
                    Button('取消')
                      .fontSize(Font.caption)
                      .fontColor(TextToken.primary)
                      .backgroundColor('rgba(255,255,255,0.12)')
                      .borderRadius(Radius.full)
                      .height(30)
                      .padding({ left: 12, right: 12 })
                      .onClick(() => {
                        this.capturingActionId = '';
                        this.capturingActionLabel = '';
                      })
                  }
                  .width('100%')
                  .padding(Space.s3)
                  .backgroundColor('rgba(255,255,255,0.09)')
                  .border({ width: 1, color: 'rgba(255,255,255,0.28)', radius: 14 })
                  .borderRadius(14)
                }

                Column({ space: Space.s1 }) {
                  ForEach(SWITCH_ACTIONS, (act: SwitchActionDef) => {
                    Row({ space: Space.s2 }) {
                      Text(act.label)
                        .fontSize(Font.label)
                        .fontColor(TextToken.primary)
                        .layoutWeight(1)

                      Text(keyCodeName(effectiveKeyCodeForAction(act.id, this.cfg)))
                        .fontSize(Font.caption)
                        .fontColor(this.cfg.customBindings[act.id] !== undefined ? '#FFFFFF' : TextToken.secondary)
                        .padding({ left: 10, right: 10, top: 4, bottom: 4 })
                        .backgroundColor('rgba(255,255,255,0.07)')
                        .borderRadius(Radius.full)

                      if (this.cfg.customBindings[act.id] !== undefined) {
                        Button('重置')
                          .fontSize(Font.micro)
                          .fontColor(TextToken.tertiary)
                          .backgroundColor('rgba(0,0,0,0)')
                          .height(28)
                          .padding({ left: 8, right: 8 })
                          .onClick(() => this.clearSingleBinding(act.id))
                      }

                      Button(this.capturingActionId === act.id ? '等待按键…' : '改键')
                        .fontSize(Font.caption)
                        .fontWeight(this.capturingActionId === act.id ? FontWeight.Bold : FontWeight.Regular)
                        .fontColor(this.capturingActionId === act.id ? '#05070B' : TextToken.primary)
                        .backgroundColor(this.capturingActionId === act.id ? '#F8FAFC' : 'rgba(255,255,255,0.08)')
                        .border({ width: 1, color: this.capturingActionId === act.id ? '#FFFFFF' : 'rgba(255,255,255,0.14)', radius: Radius.full })
                        .borderRadius(Radius.full)
                        .height(30)
                        .padding({ left: 12, right: 12 })
                        .onClick(() => this.startCapture(act))
                    }
                    .width('100%')
                    .padding({ left: Space.s3, right: Space.s3, top: 7, bottom: 7 })
                    .backgroundColor('rgba(255,255,255,0.035)')
                    .borderRadius(12)
                  }, (act: SwitchActionDef) => `${act.id}_${effectiveKeyCodeForAction(act.id, this.cfg)}_${this.capturingActionId === act.id ? '1' : '0'}`)
                }
                .width('100%')
              }

              // ============ Group 3: Live Gamepad Tester ============
              if (!this.landscape || this.group === 3) {
                this.heading('实时按键与摇杆测试')

                Column({ space: Space.s3 }) {
                  // Dual Stick Canvases + Triggers
                  Row({ space: Space.s4 }) {
                    Column({ space: Space.s1 }) {
                      Text('左摇杆 (LS)')
                        .fontSize(Font.caption)
                        .fontColor(TextToken.secondary)
                      Canvas(this.lsCtx)
                        .width(124)
                        .height(124)
                        .onReady(() => this.drawStickCanvases())
                      Text(`X: ${this.liveLx}  Y: ${this.liveLy}`)
                        .fontSize(Font.micro)
                        .fontColor(TextToken.tertiary)
                    }
                    .layoutWeight(1)
                    .alignItems(HorizontalAlign.Center)

                    Column({ space: Space.s1 }) {
                      Text('右摇杆 (RS)')
                        .fontSize(Font.caption)
                        .fontColor(TextToken.secondary)
                      Canvas(this.rsCtx)
                        .width(124)
                        .height(124)
                        .onReady(() => this.drawStickCanvases())
                      Text(`X: ${this.liveRx}  Y: ${this.liveRy}`)
                        .fontSize(Font.micro)
                        .fontColor(TextToken.tertiary)
                    }
                    .layoutWeight(1)
                    .alignItems(HorizontalAlign.Center)
                  }
                  .width('100%')

                  // Analog Trigger Bars
                  Row({ space: Space.s4 }) {
                    Column({ space: 4 }) {
                      Row() {
                        Text('ZL 扳机').fontSize(Font.caption).fontColor(TextToken.secondary)
                        Blank()
                        Text(`${Math.round(this.liveZlVal * 100)}%`).fontSize(Font.caption).fontColor(TextToken.primary)
                      }.width('100%')
                      Progress({ value: Math.round(this.liveZlVal * 100), total: 100, type: ProgressType.Linear })
                        .width('100%')
                        .color('#F8FAFC')
                        .backgroundColor('rgba(255,255,255,0.12)')
                    }.layoutWeight(1)

                    Column({ space: 4 }) {
                      Row() {
                        Text('ZR 扳机').fontSize(Font.caption).fontColor(TextToken.secondary)
                        Blank()
                        Text(`${Math.round(this.liveZrVal * 100)}%`).fontSize(Font.caption).fontColor(TextToken.primary)
                      }.width('100%')
                      Progress({ value: Math.round(this.liveZrVal * 100), total: 100, type: ProgressType.Linear })
                        .width('100%')
                        .color('#F8FAFC')
                        .backgroundColor('rgba(255,255,255,0.12)')
                    }.layoutWeight(1)
                  }
                  .width('100%')

                  // Button status matrix
                  Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start }) {
                    this.testChip('A', 1 << 0)
                    this.testChip('B', 1 << 1)
                    this.testChip('X', 1 << 2)
                    this.testChip('Y', 1 << 3)
                    this.testChip('L', 1 << 6)
                    this.testChip('R', 1 << 7)
                    this.testChip('ZL', 1 << 8)
                    this.testChip('ZR', 1 << 9)
                    this.testChip('L3', 1 << 4)
                    this.testChip('R3', 1 << 5)
                    this.testChip('+', 1 << 10)
                    this.testChip('−', 1 << 11)
                    this.testChip('↑', 1 << 13)
                    this.testChip('↓', 1 << 15)
                    this.testChip('←', 1 << 12)
                    this.testChip('→', 1 << 14)
                  }
                  .width('100%')

                  // Raw event telemetry line
                  Text(this.lastRawEvent)
                    .fontSize(Font.caption)
                    .fontColor(TextToken.secondary)
                    .width('100%')
                    .padding(Space.s2)
                    .backgroundColor(Bg.elevated)
                    .borderRadius(Radius.sm)
                }
                .width('100%')
                .padding(Space.s4)
                .backgroundColor(Control.cardBg)
                .border({ width: 1, color: Control.cardBorder, radius: Radius.md })
                .borderRadius(Radius.md)
              }

              Blank().height(Space.s6)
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
    }
    .id('ctrl_mgr_root')
    .focusable(true)
    .defaultFocus(true)
    .width('100%')
    .height('100%')
    .backgroundColor(Bg.base)
    .onKeyEvent((event: KeyEvent) => this.onKeyInput(event))
    .onFocusAxisEvent((event: FocusAxisEvent) => this.onAxisInput(event))
    .onAreaChange((_o: Area, n: Area) => {
      const w: number = n.width as number;
      const h: number = n.height as number;
      if (w > 0 && h > 0) this.landscape = w > h;
    })
  }
}
