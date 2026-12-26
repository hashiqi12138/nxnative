/*
 * InGameDrawer.ets — Prototype-matched slim smoked-obsidian quick drawer (nx2ohos_prototype.html .ingame-drawer).
 *
 * Main view fits 100% inside a 292vp right-docked glass slab with ZERO scrolling:
 *   - Header: 38x38 squircle icon + title + ● ARM64 原生运行中 + crisp 28x28 circular ✕
 *   - Ultra-compact 4-pill quick toggle strip (按键 / 声音 / 浮窗 / 录制)
 *   - Single grouped glass menu card (金手指 / 调整虚拟键位 / 上报问题 / 显示与控制 →)
 *   - ALWAYS pinned at bottom: smoked-titanium Hold-to-Exit control (never buried under scroll!)
 *
 * Secondary controls (音量调节 / 外接手柄 / 虚拟手柄 / 画面比例 / 性能浮窗位置) live cleanly inside
 * an in-place "显示与控制" sub-view with a crisp "← 返回" header.
 */

import { Text as TextToken, Semantic, Space, Font, Radius } from '../theme/Tokens';

@Component
struct DrawerRowIcon {
  @Prop kind: string = 'cheats';
  private ctx: CanvasRenderingContext2D = new CanvasRenderingContext2D(new RenderingContextSettings(true));

  private draw(): void {
    const c: CanvasRenderingContext2D = this.ctx;
    const w: number = 16;
    const h: number = 16;
    const s: number = Math.min(w, h) / 24;
    c.clearRect(0, 0, w, h);
    c.save();
    c.scale(s, s);
    c.strokeStyle = 'rgba(255,255,255,0.68)';
    c.fillStyle = 'rgba(255,255,255,0.72)';
    c.lineWidth = 1.9;
    c.lineCap = 'round';
    c.lineJoin = 'round';

    if (this.kind === 'cheats') {
      c.beginPath();
      c.moveTo(13, 2);
      c.lineTo(3, 14);
      c.lineTo(11, 14);
      c.lineTo(10, 22);
      c.lineTo(21, 10);
      c.lineTo(13, 10);
      c.closePath();
      c.stroke();
    } else if (this.kind === 'pad') {
      c.beginPath();
      c.moveTo(6, 6);
      c.lineTo(18, 6);
      c.quadraticCurveTo(22, 6, 22, 10);
      c.lineTo(22, 14);
      c.quadraticCurveTo(22, 18, 18, 18);
      c.lineTo(6, 18);
      c.quadraticCurveTo(2, 18, 2, 14);
      c.lineTo(2, 10);
      c.quadraticCurveTo(2, 6, 6, 6);
      c.closePath();
      c.stroke();
      c.beginPath();
      c.moveTo(6, 12);
      c.lineTo(10, 12);
      c.moveTo(8, 10);
      c.lineTo(8, 14);
      c.stroke();
      c.beginPath();
      c.arc(15.2, 11.4, 1.05, 0, Math.PI * 2);
      c.fill();
      c.beginPath();
      c.arc(18.0, 12.8, 1.05, 0, Math.PI * 2);
      c.fill();
    } else if (this.kind === 'report') {
      c.beginPath();
      c.moveTo(12, 22);
      c.bezierCurveTo(12, 22, 20, 18, 20, 12);
      c.lineTo(20, 5);
      c.lineTo(12, 2);
      c.lineTo(4, 5);
      c.lineTo(4, 12);
      c.bezierCurveTo(4, 18, 12, 22, 12, 22);
      c.closePath();
      c.stroke();
      c.beginPath();
      c.moveTo(12, 8);
      c.lineTo(12, 12.2);
      c.stroke();
      c.beginPath();
      c.arc(12, 15.6, 0.95, 0, Math.PI * 2);
      c.fill();
    } else {
      c.beginPath();
      c.moveTo(4, 7.5);
      c.lineTo(7, 7.5);
      c.moveTo(12, 7.5);
      c.lineTo(20, 7.5);
      c.moveTo(4, 16.5);
      c.lineTo(12, 16.5);
      c.moveTo(17, 16.5);
      c.lineTo(20, 16.5);
      c.stroke();
      c.beginPath();
      c.arc(9.5, 7.5, 2.3, 0, Math.PI * 2);
      c.stroke();
      c.beginPath();
      c.arc(14.5, 16.5, 2.3, 0, Math.PI * 2);
      c.stroke();
    }
    c.restore();
  }

  build() {
    Canvas(this.ctx)
      .width(16)
      .height(16)
      .flexShrink(0)
      .onReady(() => this.draw())
  }
}

@Component
export struct InGameDrawer {
  @Prop @Watch('onVisibleChange') visible: boolean = false;
  @Prop gameTitle: string = '';
  @Prop gameIconPath: string = '';
  @Prop audioVolume: number = 100;
  @Prop audioMuted: boolean = false;
  @Prop padVisible: boolean = true;
  @Prop padOpacity: number = 1.0;
  @Prop padScale: number = 1.0;
  @Prop stickDeadzone: number = 0.06;
  @Prop hapticsEnabled: boolean = true;
  @Prop floatingStick: boolean = false;
  @Prop hudMode: number = 1;
  @Prop hudRightCorner: boolean = false;
  @Prop aspectMode: string = 'stretch';
  @Prop recording: boolean = true;
  @Prop connectedPads: number = 0;
  @Prop faceLayout: string = 'nintendo';
  @Prop autoHideVirtualPad: string = 'dim';
  @Prop cheatsBadge: string = '未加载';

  onClose: () => void = () => {};
  onVolumeDelta: (delta: number) => void = (_d: number) => {};
  onToggleMute: () => void = () => {};
  onTogglePadVisible: (v: boolean) => void = (_v: boolean) => {};
  onOpacityDelta: (delta: number) => void = (_d: number) => {};
  onScaleDelta: (delta: number) => void = (_d: number) => {};
  onDeadzoneDelta: (delta: number) => void = (_d: number) => {};
  onToggleHaptics: (v: boolean) => void = (_v: boolean) => {};
  onToggleFloatingStick: (v: boolean) => void = (_v: boolean) => {};
  onOpenPadEditor: () => void = () => {};
  onSetHudMode: (mode: number) => void = (_m: number) => {};
  onSetHudCorner: (right: boolean) => void = (_r: boolean) => {};
  onSetAspectMode: (mode: string) => void = (_m: string) => {};
  onSetFaceLayout: (mode: string) => void = (_m: string) => {};
  onSetAutoHidePad: (mode: string) => void = (_m: string) => {};
  onToggleRecording: () => void = () => {};
  onOpenCheats: () => void = () => {};
  onOpenReport: () => void = () => {};
  onRequestExit: () => void = () => {};

  @State private drawerPage: string = 'main';
  @State private exitHoldPct: number = 0;
  @State private exitArmed: boolean = false;
  @State private exitSaving: boolean = false;
  private exitTimer: number = -1;
  private exitArmTimer: number = -1;
  private exitHoldStart: number = 0;
  private exitDownY: number = 0;
  private exitCancelledByScroll: boolean = false;

  onVisibleChange(): void {
    if (this.visible) {
      this.drawerPage = 'main';
      this.resetExitState();
    } else {
      this.clearExitTimers();
    }
  }

  aboutToDisappear(): void {
    this.clearExitTimers();
  }

  private clearExitTimers(): void {
    if (this.exitTimer >= 0) { clearInterval(this.exitTimer); this.exitTimer = -1; }
    if (this.exitArmTimer >= 0) { clearTimeout(this.exitArmTimer); this.exitArmTimer = -1; }
  }

  private resetExitState(): void {
    this.clearExitTimers();
    this.exitHoldPct = 0;
    this.exitArmed = false;
    this.exitSaving = false;
  }

  private commitExit(): void {
    if (this.exitSaving) return;
    this.clearExitTimers();
    this.exitSaving = true;
    this.exitArmed = false;
    this.exitHoldPct = 100;
    this.exitArmTimer = setTimeout(() => {
      this.onRequestExit();
      this.resetExitState();
    }, 260);
  }

  private onExitTouch(e: TouchEvent): void {
    if (this.exitSaving) return;
    const ty: number = e.touches.length > 0 ? e.touches[0].y : 0;
    if (e.type === TouchType.Down) {
      this.exitHoldStart = Date.now();
      this.exitDownY = ty;
      this.exitCancelledByScroll = false;
      if (this.exitTimer >= 0) clearInterval(this.exitTimer);
      this.exitTimer = setInterval(() => {
        if (this.exitCancelledByScroll) return;
        const pct: number = Math.min(100, Math.round(((Date.now() - this.exitHoldStart) / 680) * 100));
        this.exitHoldPct = pct;
        if (pct >= 100) {
          this.commitExit();
        }
      }, 32);
    } else if (e.type === TouchType.Move) {
      if (!this.exitCancelledByScroll && Math.abs(ty - this.exitDownY) > 12) {
        this.exitCancelledByScroll = true;
        if (this.exitTimer >= 0) { clearInterval(this.exitTimer); this.exitTimer = -1; }
        this.exitHoldPct = 0;
      }
    } else if (e.type === TouchType.Up || e.type === TouchType.Cancel) {
      if (this.exitTimer >= 0) { clearInterval(this.exitTimer); this.exitTimer = -1; }
      if (this.exitSaving || this.exitCancelledByScroll) {
        this.exitCancelledByScroll = false;
        this.exitHoldPct = 0;
        return;
      }
      const heldMs: number = Date.now() - this.exitHoldStart;
      if (e.type === TouchType.Up && heldMs < 240) {
        if (this.exitArmed) {
          this.commitExit();
        } else {
          this.exitArmed = true;
          this.exitHoldPct = 0;
          if (this.exitArmTimer >= 0) clearTimeout(this.exitArmTimer);
          this.exitArmTimer = setTimeout(() => {
            this.exitArmed = false;
            this.exitArmTimer = -1;
          }, 3200);
        }
      } else {
        this.exitHoldPct = 0;
      }
    }
  }

  @Builder
  closeCircle() {
    Button('✕')
      .fontSize(12)
      .fontColor('rgba(255,255,255,0.80)')
      .backgroundColor('rgba(255,255,255,0.07)')
      .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
      .borderRadius(Radius.full)
      .width(28)
      .height(28)
      .padding(0)
      .flexShrink(0)
      .onClick(() => this.onClose())
      .accessibilityText('关闭菜单')
  }

  @Builder
  miniPillToggle(label: string, active: boolean, dotColor: string, onTap: () => void) {
    Row({ space: 4 }) {
      Circle({ width: 5, height: 5 })
        .fill(active ? dotColor : 'rgba(255,255,255,0.22)')
      Text(label)
        .fontSize(10.5)
        .fontWeight(active ? FontWeight.Medium : FontWeight.Regular)
        .fontColor(active ? '#FFFFFF' : TextToken.tertiary)
    }
    .layoutWeight(1)
    .height(28)
    .justifyContent(FlexAlign.Center)
    .alignItems(VerticalAlign.Center)
    .backgroundColor(active ? 'rgba(255,255,255,0.09)' : 'rgba(255,255,255,0.03)')
    .border({ width: 1, color: active ? 'rgba(255,255,255,0.18)' : 'rgba(255,255,255,0.06)', radius: Radius.full })
    .borderRadius(Radius.full)
    .onClick(onTap)
  }

  @Builder
  menuRow(iconKind: string, label: string, trailing: string, isLast: boolean, onTap: () => void) {
    Row({ space: 10 }) {
      DrawerRowIcon({ kind: iconKind })

      Text(label)
        .fontSize(12.5)
        .fontWeight(FontWeight.Medium)
        .fontColor('rgba(241,245,249,0.92)')
        .layoutWeight(1)
        .textAlign(TextAlign.Start)

      if (trailing.length > 0) {
        Text(trailing)
          .fontSize(11)
          .fontColor('rgba(203,213,225,0.52)')
          .maxLines(1)
      }

      Text('→')
        .fontSize(12)
        .fontColor('rgba(255,255,255,0.34)')
    }
    .width('100%')
    .height(40)
    .padding({ left: 14, right: 14 })
    .alignItems(VerticalAlign.Center)
    .border({ width: { bottom: isLast ? 0 : 1 }, color: 'rgba(255,255,255,0.05)' })
    .onClick(onTap)
  }

  @Builder
  compactStepper(label: string, value: string, onMinus: () => void, onPlus: () => void) {
    Row({ space: Space.s2 }) {
      Text(label)
        .fontSize(Font.caption)
        .fontColor(TextToken.secondary)
        .width(56)
      Button('−')
        .fontSize(Font.body)
        .fontColor(TextToken.primary)
        .backgroundColor('rgba(255,255,255,0.08)')
        .borderRadius(Radius.full)
        .width(34)
        .height(28)
        .padding(0)
        .onClick(onMinus)
      Text(value)
        .fontSize(Font.caption)
        .fontWeight(FontWeight.Medium)
        .fontColor(TextToken.primary)
        .layoutWeight(1)
        .textAlign(TextAlign.Center)
      Button('+')
        .fontSize(Font.body)
        .fontColor(TextToken.primary)
        .backgroundColor('rgba(255,255,255,0.08)')
        .borderRadius(Radius.full)
        .width(34)
        .height(28)
        .padding(0)
        .onClick(onPlus)
    }
    .width('100%')
  }

  @Builder
  exitControl() {
    Column() {
      Stack({ alignContent: Alignment.Start }) {
        // Liquid left-to-right sweep fill
        Column()
          .width(`${this.exitHoldPct}%`)
          .height('100%')
          .linearGradient({
            angle: 90,
            colors: this.exitSaving
              ? [['rgba(16,185,129,0.20)', 0.0], ['rgba(52,211,153,0.34)', 1.0]]
              : [['rgba(244,63,94,0.16)', 0.0], ['rgba(251,146,60,0.28)', 1.0]]
          })
          .animation({ duration: 60, curve: Curve.Linear })

        Row({ space: 12 }) {
          // Recessed circular power-icon well + live ring progress
          Stack({ alignContent: Alignment.Center }) {
            Progress({ value: this.exitHoldPct, total: 100, type: ProgressType.Ring })
              .width(36)
              .height(36)
              .color(this.exitSaving ? Semantic.success : '#FB7185')
              .backgroundColor('rgba(255,255,255,0.08)')
              .style({ strokeWidth: 1.8 })
            Text(this.exitSaving ? '✓' : '⏻')
              .fontSize(14)
              .fontWeight(FontWeight.Medium)
              .fontColor(this.exitSaving ? '#6EE7B7' : '#FDA4AF')
          }
          .width(36)
          .height(36)
          .borderRadius(Radius.full)
          .backgroundColor('rgba(0,0,0,0.36)')
          .flexShrink(0)

          Column({ space: 2 }) {
            Text(this.exitSaving ? '已安全保存' : (this.exitArmed ? '确认保存并退出？' : '保存并退出'))
              .fontSize(13)
              .fontWeight(FontWeight.Bold)
              .fontColor('#F8FAFC')
            Text(this.exitSaving ? '正在返回游戏库…'
              : (this.exitArmed ? '再点一次，或长按蓄力退出' : '存档与管线自动落盘'))
              .fontSize(10.5)
              .fontColor(this.exitSaving ? '#6EE7B7' : (this.exitArmed ? '#FDA4AF' : 'rgba(203,213,225,0.52)'))
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
          }
          .layoutWeight(1)
          .alignItems(HorizontalAlign.Start)

          Text(this.exitSaving ? '完成' : (this.exitArmed ? '确认' : '长按'))
            .fontSize(10)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.exitSaving ? '#D1FAE5' : (this.exitArmed ? '#FFE4E6' : 'rgba(255,255,255,0.48)'))
            .padding({ left: 8, right: 8, top: 3, bottom: 3 })
            .backgroundColor(this.exitSaving ? 'rgba(16,185,129,0.22)'
              : (this.exitArmed ? 'rgba(244,63,94,0.22)' : 'rgba(255,255,255,0.05)'))
            .border({
              width: 1,
              color: this.exitSaving ? 'rgba(52,211,153,0.42)'
                : (this.exitArmed ? 'rgba(251,113,133,0.45)' : 'rgba(255,255,255,0.08)'),
              radius: Radius.full
            })
            .borderRadius(Radius.full)
        }
        .width('100%')
        .height('100%')
        .padding({ left: 14, right: 14 })
        .alignItems(VerticalAlign.Center)
      }
      .width('100%')
      .height(60)
      .borderRadius(18)
      .clip(true)
      .linearGradient({
        angle: 180,
        colors: this.exitArmed
          ? [['rgba(244,63,94,0.14)', 0.0], ['rgba(190,18,60,0.08)', 1.0]]
          : [['rgba(255,255,255,0.065)', 0.0], ['rgba(255,255,255,0.025)', 1.0]]
      })
      .border({
        width: 1,
        color: this.exitSaving ? 'rgba(52,211,153,0.45)'
          : (this.exitArmed ? 'rgba(251,113,133,0.52)' : 'rgba(255,255,255,0.11)'),
        radius: 18
      })
      .shadow({ radius: 18, color: 'rgba(0,0,0,0.42)', offsetX: 0, offsetY: 6 })
      .scale({ x: this.exitHoldPct > 0 && !this.exitSaving ? 0.98 : 1, y: this.exitHoldPct > 0 && !this.exitSaving ? 0.98 : 1 })
      .animation({ duration: 180, curve: Curve.FastOutSlowIn })
      .onTouch((e: TouchEvent) => this.onExitTouch(e))
      .accessibilityText('保存并退出游戏，长按或双击确认')
      .accessibilityRole(AccessibilityRoleType.BUTTON)
    }
    .width('100%')
    .padding({ top: 12 })
    .border({ width: { top: 1 }, color: 'rgba(255,255,255,0.06)' })
  }

  @Builder
  mainView() {
    Column() {
      // Top identity + crisp 28vp close circle (matches prototype verbatim!)
      Row({ space: 10 }) {
        if (this.gameIconPath.length > 0) {
          Image(this.gameIconPath)
            .width(38)
            .height(38)
            .borderRadius(9)
            .objectFit(ImageFit.Cover)
            .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: 9 })
            .flexShrink(0)
        } else {
          Column() {
            Text(this.gameTitle.length > 0 ? this.gameTitle.substring(0, 1).toUpperCase() : 'G')
              .fontSize(15)
              .fontWeight(FontWeight.Bold)
              .fontColor('rgba(241,245,249,0.78)')
          }
          .width(38)
          .height(38)
          .borderRadius(9)
          .justifyContent(FlexAlign.Center)
          .alignItems(HorizontalAlign.Center)
          .backgroundColor('rgba(255,255,255,0.06)')
          .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: 9 })
          .flexShrink(0)
        }
        Column({ space: 2 }) {
          Text(this.gameTitle.length > 0 ? this.gameTitle : '游戏菜单')
            .fontSize(13.5)
            .fontWeight(FontWeight.Bold)
            .fontColor('#FFFFFF')
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Row({ space: 5 }) {
            Circle({ width: 5, height: 5 })
              .fill(Semantic.success)
              .shadow({ radius: 6, color: Semantic.success, offsetX: 0, offsetY: 0 })
            Text('ARM64 原生运行中')
              .fontSize(10.5)
              .fontColor('rgba(203,213,225,0.48)')
          }
          .alignItems(VerticalAlign.Center)
        }
        .layoutWeight(1)
        .alignItems(HorizontalAlign.Start)

        this.closeCircle()
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      // Compact 4-pill quick toggle strip (fits one tidy 32vp row!)
      Row({ space: 6 }) {
        this.miniPillToggle('按键', this.padVisible, '#F8FAFC', () => this.onTogglePadVisible(!this.padVisible))
        this.miniPillToggle(this.audioMuted ? '静音' : '声音', !this.audioMuted, Semantic.success, () => this.onToggleMute())
        this.miniPillToggle(this.hudMode === 0 ? '关帧' : (this.hudMode === 2 ? '专业' : '简洁'),
          this.hudMode > 0, Semantic.success, () => this.onSetHudMode((this.hudMode + 1) % 3))
        this.miniPillToggle(this.recording ? 'REC' : '录制', this.recording, '#FB7185', () => this.onToggleRecording())
      }
      .width('100%')
      .margin({ top: 12 })

      // Single grouped glass menu card (mirrors prototype .set-group!)
      Column() {
        this.menuRow('cheats', '金手指', this.cheatsBadge, false, () => this.onOpenCheats())
        this.menuRow('pad', '调整虚拟键位', '', false, () => this.onOpenPadEditor())
        this.menuRow('report', '上报问题', '', false, () => this.onOpenReport())
        this.menuRow('display', '显示与控制', this.audioMuted ? '静音' : `${this.audioVolume}%`, true, () => {
          this.drawerPage = 'more';
        })
      }
      .width('100%')
      .backgroundColor('rgba(255,255,255,0.04)')
      .border({ width: 1, color: 'rgba(255,255,255,0.08)', radius: 16 })
      .borderRadius(16)
      .clip(true)
      .margin({ top: 12 })

      Blank()

      // ALWAYS visible bottom-pinned Hold-to-Exit control (ZERO scrolling!)
      this.exitControl()
    }
    .width('100%')
    .height('100%')
  }

  @Builder
  moreView() {
    Column({ space: 10 }) {
      // Sub-view header
      Row({ space: 8 }) {
        Button('← 返回')
          .fontSize(11)
          .fontColor('#FFFFFF')
          .backgroundColor('rgba(255,255,255,0.07)')
          .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
          .borderRadius(Radius.full)
          .height(28)
          .padding({ left: 10, right: 10 })
          .onClick(() => { this.drawerPage = 'main'; })

        Text('显示与控制')
          .fontSize(13)
          .fontWeight(FontWeight.Bold)
          .fontColor('#FFFFFF')
          .layoutWeight(1)
          .textAlign(TextAlign.Start)

        this.closeCircle()
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      Scroll() {
        Column({ space: 10 }) {
          // Audio
          Column({ space: 8 }) {
            Row() {
              Text('音量调节').fontSize(Font.caption).fontWeight(FontWeight.Bold).fontColor(TextToken.primary)
              Blank()
              Text(this.audioMuted ? '已静音' : `${this.audioVolume}%`)
                .fontSize(Font.caption)
                .fontColor(this.audioMuted ? '#FDA4AF' : TextToken.secondary)
            }.width('100%')
            Row() {
              Column()
                .layoutWeight(Math.max(1, this.audioMuted ? 0 : this.audioVolume))
                .height(3.5)
                .backgroundColor(this.audioMuted ? '#FB7185' : '#F8FAFC')
                .borderRadius(Radius.full)
              Column()
                .layoutWeight(Math.max(1, 100 - (this.audioMuted ? 0 : this.audioVolume)))
                .height(3.5)
                .backgroundColor('rgba(255,255,255,0.12)')
                .borderRadius(Radius.full)
            }.width('100%')
            Row({ space: 8 }) {
              Button('−').fontSize(Font.body).fontColor(TextToken.primary)
                .backgroundColor('rgba(255,255,255,0.07)').borderRadius(Radius.full).width(38).height(28).padding(0)
                .onClick(() => this.onVolumeDelta(-10))
              Button(this.audioMuted ? '取消静音' : '一键静音').fontSize(Font.micro)
                .fontColor(this.audioMuted ? '#FFE4E6' : TextToken.primary)
                .backgroundColor(this.audioMuted ? 'rgba(244,63,94,0.24)' : 'rgba(255,255,255,0.07)')
                .borderRadius(Radius.full).layoutWeight(1).height(28)
                .onClick(() => this.onToggleMute())
              Button('+').fontSize(Font.body).fontColor(TextToken.primary)
                .backgroundColor('rgba(255,255,255,0.07)').borderRadius(Radius.full).width(38).height(28).padding(0)
                .onClick(() => this.onVolumeDelta(10))
            }.width('100%')
          }
          .width('100%')
          .padding(12)
          .backgroundColor('rgba(255,255,255,0.04)')
          .border({ width: 1, color: 'rgba(255,255,255,0.08)', radius: 14 })
          .borderRadius(14)

          // Physical controller (collapse controls to a slim status row when no pad is connected)
          Column({ space: this.connectedPads > 0 ? 8 : 0 }) {
            Row({ space: 6 }) {
              Circle({ width: 6, height: 6 }).fill(this.connectedPads > 0 ? Semantic.success : 'rgba(255,255,255,0.24)')
              Text('外接手柄').fontSize(Font.caption).fontWeight(FontWeight.Bold).fontColor(TextToken.primary)
              Blank()
              Text(this.connectedPads > 0 ? `已连接 ${this.connectedPads} 个` : '未连接')
                .fontSize(Font.micro).fontColor(this.connectedPads > 0 ? Semantic.success : TextToken.tertiary)
            }.width('100%')
            if (this.connectedPads > 0) {
              Row({ space: 6 }) {
                Button('任天堂布局').layoutWeight(1).height(28).fontSize(Font.micro)
                  .fontWeight(this.faceLayout === 'nintendo' ? FontWeight.Bold : FontWeight.Regular)
                  .fontColor(this.faceLayout === 'nintendo' ? '#05070B' : TextToken.secondary)
                  .backgroundColor(this.faceLayout === 'nintendo' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                  .borderRadius(Radius.full).onClick(() => this.onSetFaceLayout('nintendo'))
                Button('Xbox 互换').layoutWeight(1).height(28).fontSize(Font.micro)
                  .fontWeight(this.faceLayout === 'xbox' ? FontWeight.Bold : FontWeight.Regular)
                  .fontColor(this.faceLayout === 'xbox' ? '#05070B' : TextToken.secondary)
                  .backgroundColor(this.faceLayout === 'xbox' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                  .borderRadius(Radius.full).onClick(() => this.onSetFaceLayout('xbox'))
              }.width('100%')
              Row({ space: 6 }) {
                Button('淡出触控').layoutWeight(1).height(26).fontSize(10)
                  .fontWeight(this.autoHideVirtualPad === 'dim' ? FontWeight.Bold : FontWeight.Regular)
                  .fontColor(this.autoHideVirtualPad === 'dim' ? '#05070B' : TextToken.secondary)
                  .backgroundColor(this.autoHideVirtualPad === 'dim' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                  .borderRadius(Radius.full).onClick(() => this.onSetAutoHidePad('dim'))
                Button('隐藏触控').layoutWeight(1).height(26).fontSize(10)
                  .fontWeight(this.autoHideVirtualPad === 'hide' ? FontWeight.Bold : FontWeight.Regular)
                  .fontColor(this.autoHideVirtualPad === 'hide' ? '#05070B' : TextToken.secondary)
                  .backgroundColor(this.autoHideVirtualPad === 'hide' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                  .borderRadius(Radius.full).onClick(() => this.onSetAutoHidePad('hide'))
                Button('常显触控').layoutWeight(1).height(26).fontSize(10)
                  .fontWeight(this.autoHideVirtualPad === 'keep' ? FontWeight.Bold : FontWeight.Regular)
                  .fontColor(this.autoHideVirtualPad === 'keep' ? '#05070B' : TextToken.secondary)
                  .backgroundColor(this.autoHideVirtualPad === 'keep' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                  .borderRadius(Radius.full).onClick(() => this.onSetAutoHidePad('keep'))
              }.width('100%')
            }
          }
          .width('100%')
          .padding({ left: 12, right: 12, top: this.connectedPads > 0 ? 12 : 11, bottom: this.connectedPads > 0 ? 12 : 11 })
          .backgroundColor('rgba(255,255,255,0.04)')
          .border({ width: 1, color: 'rgba(255,255,255,0.08)', radius: 14 })
          .borderRadius(14)

          // Virtual pad tuning
          Column({ space: 6 }) {
            Text('虚拟手柄').fontSize(Font.caption).fontWeight(FontWeight.Bold).fontColor(TextToken.primary).width('100%')
            this.compactStepper('透明度', `${Math.round(this.padOpacity * 100)}%`,
              () => this.onOpacityDelta(-0.1), () => this.onOpacityDelta(0.1))
            this.compactStepper('大小', `${this.padScale.toFixed(2)}×`,
              () => this.onScaleDelta(-0.05), () => this.onScaleDelta(0.05))
            this.compactStepper('摇杆死区', `${Math.round(this.stickDeadzone * 100)}%`,
              () => this.onDeadzoneDelta(-0.02), () => this.onDeadzoneDelta(0.02))
            Row() {
              Text('按键触觉反馈').fontSize(Font.micro).fontColor(TextToken.secondary).layoutWeight(1)
              Toggle({ type: ToggleType.Switch, isOn: this.hapticsEnabled })
                .selectedColor(Semantic.success).onChange((v: boolean) => this.onToggleHaptics(v))
            }.width('100%')
            Row() {
              Text('浮动动态摇杆').fontSize(Font.micro).fontColor(TextToken.secondary).layoutWeight(1)
              Toggle({ type: ToggleType.Switch, isOn: this.floatingStick })
                .selectedColor(Semantic.success).onChange((v: boolean) => this.onToggleFloatingStick(v))
            }.width('100%')
          }
          .width('100%')
          .padding(12)
          .backgroundColor('rgba(255,255,255,0.04)')
          .border({ width: 1, color: 'rgba(255,255,255,0.08)', radius: 14 })
          .borderRadius(14)

          // Aspect ratio & HUD corner
          Column({ space: 8 }) {
            Text('画面比例').fontSize(Font.caption).fontWeight(FontWeight.Bold).fontColor(TextToken.primary).width('100%')
            Row({ space: 6 }) {
              Button('全屏').layoutWeight(1).height(26).fontSize(10.5)
                .fontWeight(this.aspectMode === 'stretch' ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.aspectMode === 'stretch' ? '#05070B' : TextToken.secondary)
                .backgroundColor(this.aspectMode === 'stretch' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full).onClick(() => this.onSetAspectMode('stretch'))
              Button('16:9').layoutWeight(1).height(26).fontSize(10.5)
                .fontWeight(this.aspectMode === '16:9' ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.aspectMode === '16:9' ? '#05070B' : TextToken.secondary)
                .backgroundColor(this.aspectMode === '16:9' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full).onClick(() => this.onSetAspectMode('16:9'))
              Button('4:3').layoutWeight(1).height(26).fontSize(10.5)
                .fontWeight(this.aspectMode === '4:3' ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.aspectMode === '4:3' ? '#05070B' : TextToken.secondary)
                .backgroundColor(this.aspectMode === '4:3' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full).onClick(() => this.onSetAspectMode('4:3'))
              Button('21:9').layoutWeight(1).height(26).fontSize(10.5)
                .fontWeight(this.aspectMode === '21:9' ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.aspectMode === '21:9' ? '#05070B' : TextToken.secondary)
                .backgroundColor(this.aspectMode === '21:9' ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full).onClick(() => this.onSetAspectMode('21:9'))
            }.width('100%')

            Text('性能浮窗位置').fontSize(Font.caption).fontWeight(FontWeight.Bold).fontColor(TextToken.primary).width('100%').margin({ top: 2 })
            Row({ space: 6 }) {
              Button('停靠左上').layoutWeight(1).height(26).fontSize(10.5)
                .fontWeight(!this.hudRightCorner ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(!this.hudRightCorner ? '#05070B' : TextToken.secondary)
                .backgroundColor(!this.hudRightCorner ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full).onClick(() => this.onSetHudCorner(false))
              Button('停靠右上').layoutWeight(1).height(26).fontSize(10.5)
                .fontWeight(this.hudRightCorner ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.hudRightCorner ? '#05070B' : TextToken.secondary)
                .backgroundColor(this.hudRightCorner ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                .borderRadius(Radius.full).onClick(() => this.onSetHudCorner(true))
            }.width('100%')
          }
          .width('100%')
          .padding(12)
          .backgroundColor('rgba(255,255,255,0.04)')
          .border({ width: 1, color: 'rgba(255,255,255,0.08)', radius: 14 })
          .borderRadius(14)
        }
        .width('100%')
        .padding({ bottom: 6 })
      }
      .layoutWeight(1)
      .scrollBar(BarState.Off)
    }
    .width('100%')
    .height('100%')
  }

  build() {
    if (this.visible) {
      Stack({ alignContent: Alignment.End }) {
        // Subtle scrim
        Column()
          .width('100%')
          .height('100%')
          .backgroundColor('rgba(4,6,12,0.46)')
          .onClick(() => this.onClose())

        // Slim 292vp smoked-obsidian glass slab (top/right/bottom 12vp margins, radius 24!)
        Column() {
          Column() {
            if (this.drawerPage === 'main') {
              this.mainView()
            } else {
              this.moreView()
            }
          }
          .width(292)
          .height('100%')
          .padding(16)
          .borderRadius(24)
          .linearGradient({
            angle: 175,
            colors: [['rgba(16,20,30,0.92)', 0.0], ['rgba(9,11,18,0.95)', 1.0]]
          })
          .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
          .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: 24 })
          .shadow({ radius: 44, color: 'rgba(0,0,0,0.68)', offsetX: -10, offsetY: 0 })
        }
        .height('100%')
        .padding({ top: 12, right: 12, bottom: 12 })
        .transition(TransitionEffect.move(TransitionEdge.END)
          .animation({ duration: 240, curve: Curve.FastOutSlowIn }))
      }
      .width('100%')
      .height('100%')
    }
  }
}
