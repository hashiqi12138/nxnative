/*
 * InGameDrawer.ets - Frosted glass slide-over quick drawer for in-game controls (Phase 2).
 *
 * Keeps steppers instead of HarmonyOS Slider to avoid stray floating value-bubble overlays,
 * provides 2x2 quick-toggle tiles at top for instant thumb access without scrolling, and wires
 * directly to ReportSheet & ExitFlow callbacks owned by Index.ets.
 */

import { Bg, Surface, Text as TextToken, Semantic, Space, Font, Radius } from '../theme/Tokens';

@Component
export struct InGameDrawer {
  @Prop visible: boolean = false;
  @Prop gameTitle: string = '';
  @Prop audioVolume: number = 100;
  @Prop audioMuted: boolean = false;
  @Prop padVisible: boolean = true;
  @Prop padOpacity: number = 1.0;
  @Prop padScale: number = 1.0;
  @Prop stickDeadzone: number = 0.06;
  @Prop hapticsEnabled: boolean = true;
  @Prop floatingStick: boolean = false;
  @Prop hudMode: number = 1;
  @Prop hudRightCorner: boolean = true;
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

  @Builder
  quickTile(label: string, sub: string, active: boolean, activeColor: string, activeBg: string, onTap: () => void) {
    Column({ space: 2 }) {
      Row() {
        Circle({ width: 7, height: 7 })
          .fill(active ? activeColor : TextToken.tertiary)
        Blank()
        Text(sub)
          .fontSize(Font.micro)
          .fontWeight(FontWeight.Medium)
          .fontColor(active ? activeColor : TextToken.tertiary)
      }
      .width('100%')

      Text(label)
        .fontSize(Font.caption)
        .fontWeight(FontWeight.Bold)
        .fontColor(TextToken.primary)
        .width('100%')
        .textAlign(TextAlign.Start)
        .margin({ top: 4 })
    }
    .layoutWeight(1)
    .padding(Space.s3)
    .backgroundColor(active ? activeBg : Bg.card)
    .borderRadius(Radius.md)
    .border({ width: 1, color: active ? activeColor : Surface.hairlineSoft, radius: Radius.md })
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
        .backgroundColor(Bg.elevated)
        .borderRadius(Radius.sm)
        .width(34)
        .height(30)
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
        .backgroundColor(Bg.elevated)
        .borderRadius(Radius.sm)
        .width(34)
        .height(30)
        .padding(0)
        .onClick(onPlus)
    }
    .width('100%')
  }

  build() {
    if (this.visible) {
      Stack({ alignContent: Alignment.End }) {
        // Scrim
        Column()
          .width('100%')
          .height('100%')
          .backgroundColor('rgba(0,0,0,0.48)')
          .onClick(() => this.onClose())

        // Slide-over glass panel
        Scroll() {
          Column({ space: Space.s3 }) {
            // Header
            Row({ space: Space.s2 }) {
              Column({ space: 2 }) {
                Text('游戏快捷菜单')
                  .fontSize(Font.title)
                  .fontWeight(FontWeight.Bold)
                  .fontColor(TextToken.primary)
                if (this.gameTitle.length > 0) {
                  Text(this.gameTitle)
                    .fontSize(Font.micro)
                    .fontColor(TextToken.tertiary)
                    .maxLines(1)
                    .textOverflow({ overflow: TextOverflow.Ellipsis })
                }
              }
              .layoutWeight(1)
              .alignItems(HorizontalAlign.Start)

              Button('继续')
                .fontSize(Font.caption)
                .fontWeight(FontWeight.Bold)
                .fontColor(TextToken.inverse)
                .backgroundColor(Semantic.accent)
                .borderRadius(Radius.full)
                .height(30)
                .padding({ left: 14, right: 14 })
                .onClick(() => this.onClose())
            }
            .width('100%')

            // 2x2 Quick Toggle Tiles
            Row({ space: Space.s2 }) {
              this.quickTile('虚拟按键', this.padVisible ? '显示' : '隐藏',
                this.padVisible, Semantic.accent, Semantic.accentSoft,
                () => this.onTogglePadVisible(!this.padVisible))
              this.quickTile('游戏声音', this.audioMuted ? '已静音' : `${this.audioVolume}%`,
                !this.audioMuted, Semantic.accent, Semantic.accentSoft,
                () => this.onToggleMute())
            }
            .width('100%')

            Row({ space: Space.s2 }) {
              this.quickTile('性能浮窗', this.hudMode === 0 ? '关闭' : (this.hudMode === 2 ? '专业' : '简洁'),
                this.hudMode > 0, Semantic.success, Semantic.successSoft,
                () => this.onSetHudMode((this.hudMode + 1) % 3))
              this.quickTile('输入录制', this.recording ? 'REC' : '已停',
                this.recording, Semantic.coral, Semantic.coralSoft,
                () => this.onToggleRecording())
            }
            .width('100%')

            // Cheats Manager Button
            Button() {
              Row({ space: Space.s2 }) {
                Text('金手指管理')
                  .fontSize(Font.label)
                  .fontWeight(FontWeight.Medium)
                  .fontColor(TextToken.primary)
                Blank()
                Text(this.cheatsBadge)
                  .fontSize(Font.caption)
                  .fontColor(Semantic.accent)
              }
              .width('100%')
              .padding({ left: Space.s3, right: Space.s3 })
            }
            .width('100%')
            .height(38)
            .backgroundColor(Bg.card)
            .border({ width: 1, color: Surface.hairlineTop, radius: Radius.md })
            .borderRadius(Radius.md)
            .onClick(() => this.onOpenCheats())

            // Prominent Report Button (high discoverability)
            Button('故障上报（存档 + 日志）')
              .width('100%')
              .height(38)
              .fontSize(Font.label)
              .fontWeight(FontWeight.Medium)
              .fontColor(TextToken.primary)
              .backgroundColor(Semantic.accentSoft)
              .border({ width: 1, color: Semantic.accent, radius: Radius.md })
              .borderRadius(Radius.md)
              .onClick(() => this.onOpenReport())

            // Audio Card
            Column({ space: Space.s2 }) {
              Row() {
                Text('音量调节')
                  .fontSize(Font.caption)
                  .fontWeight(FontWeight.Bold)
                  .fontColor(TextToken.primary)
                Blank()
                Text(this.audioMuted ? '已静音' : `${this.audioVolume}%`)
                  .fontSize(Font.caption)
                  .fontColor(this.audioMuted ? Semantic.coral : Semantic.accent)
              }
              .width('100%')

              // Visual volume bar
              Row() {
                Column()
                  .layoutWeight(Math.max(1, this.audioMuted ? 0 : this.audioVolume))
                  .height(4)
                  .backgroundColor(this.audioMuted ? Semantic.coral : Semantic.accent)
                  .borderRadius(Radius.full)
                Column()
                  .layoutWeight(Math.max(1, 100 - (this.audioMuted ? 0 : this.audioVolume)))
                  .height(4)
                  .backgroundColor(Semantic.track)
                  .borderRadius(Radius.full)
              }
              .width('100%')

              Row({ space: Space.s2 }) {
                Button('−')
                  .fontSize(Font.body).fontColor(TextToken.primary)
                  .backgroundColor(Bg.elevated).borderRadius(Radius.sm).width(40).height(32).padding(0)
                  .onClick(() => this.onVolumeDelta(-10))
                Button(this.audioMuted ? '取消静音' : '一键静音')
                  .fontSize(Font.caption)
                  .fontColor(this.audioMuted ? Semantic.coral : TextToken.primary)
                  .backgroundColor(this.audioMuted ? Semantic.coralSoft : Bg.elevated)
                  .borderRadius(Radius.sm).layoutWeight(1).height(32)
                  .onClick(() => this.onToggleMute())
                Button('+')
                  .fontSize(Font.body).fontColor(TextToken.primary)
                  .backgroundColor(Bg.elevated).borderRadius(Radius.sm).width(40).height(32).padding(0)
                  .onClick(() => this.onVolumeDelta(10))
              }
              .width('100%')
            }
            .width('100%')
            .padding(Space.s3)
            .backgroundColor(Bg.card)
            .borderRadius(Radius.md)
            .border({ width: 1, color: Surface.hairlineSoft })

            // Physical Controller Quick Card
            Column({ space: Space.s2 }) {
              Row({ space: 6 }) {
                Circle({ width: 7, height: 7 })
                  .fill(this.connectedPads > 0 ? Semantic.success : TextToken.tertiary)
                Text('外接手柄')
                  .fontSize(Font.caption)
                  .fontWeight(FontWeight.Bold)
                  .fontColor(TextToken.primary)
                Blank()
                Text(this.connectedPads > 0 ? `已连接 ${this.connectedPads} 个` : '未连接')
                  .fontSize(Font.caption)
                  .fontColor(this.connectedPads > 0 ? Semantic.success : TextToken.tertiary)
              }
              .width('100%')

              Row({ space: Space.s2 }) {
                Button('任天堂布局')
                  .layoutWeight(1).height(30).fontSize(Font.caption)
                  .fontColor(this.faceLayout === 'nintendo' ? TextToken.inverse : TextToken.secondary)
                  .backgroundColor(this.faceLayout === 'nintendo' ? Semantic.accent : Bg.elevated)
                  .borderRadius(Radius.sm)
                  .onClick(() => this.onSetFaceLayout('nintendo'))
                Button('Xbox 互换')
                  .layoutWeight(1).height(30).fontSize(Font.caption)
                  .fontColor(this.faceLayout === 'xbox' ? TextToken.inverse : TextToken.secondary)
                  .backgroundColor(this.faceLayout === 'xbox' ? Semantic.coral : Bg.elevated)
                  .borderRadius(Radius.sm)
                  .onClick(() => this.onSetFaceLayout('xbox'))
              }
              .width('100%')

              Row({ space: Space.s2 }) {
                Button('淡出触控')
                  .layoutWeight(1).height(28).fontSize(Font.micro)
                  .fontColor(this.autoHideVirtualPad === 'dim' ? TextToken.inverse : TextToken.secondary)
                  .backgroundColor(this.autoHideVirtualPad === 'dim' ? Semantic.accent : Bg.elevated)
                  .borderRadius(Radius.sm)
                  .onClick(() => this.onSetAutoHidePad('dim'))
                Button('隐藏触控')
                  .layoutWeight(1).height(28).fontSize(Font.micro)
                  .fontColor(this.autoHideVirtualPad === 'hide' ? TextToken.inverse : TextToken.secondary)
                  .backgroundColor(this.autoHideVirtualPad === 'hide' ? Semantic.accent : Bg.elevated)
                  .borderRadius(Radius.sm)
                  .onClick(() => this.onSetAutoHidePad('hide'))
                Button('常显触控')
                  .layoutWeight(1).height(28).fontSize(Font.micro)
                  .fontColor(this.autoHideVirtualPad === 'keep' ? TextToken.inverse : TextToken.secondary)
                  .backgroundColor(this.autoHideVirtualPad === 'keep' ? Semantic.accent : Bg.elevated)
                  .borderRadius(Radius.sm)
                  .onClick(() => this.onSetAutoHidePad('keep'))
              }
              .width('100%')
            }
            .width('100%')
            .padding(Space.s3)
            .backgroundColor(Bg.card)
            .borderRadius(Radius.md)
            .border({ width: 1, color: Surface.hairlineSoft })

            // Virtual Pad Tuning Card
            Column({ space: Space.s2 }) {
              Text('虚拟手柄')
                .fontSize(Font.caption)
                .fontWeight(FontWeight.Bold)
                .fontColor(TextToken.primary)
                .width('100%')

              this.compactStepper('透明度', `${Math.round(this.padOpacity * 100)}%`,
                () => this.onOpacityDelta(-0.1), () => this.onOpacityDelta(0.1))
              this.compactStepper('大小', `${this.padScale.toFixed(2)}×`,
                () => this.onScaleDelta(-0.05), () => this.onScaleDelta(0.05))
              this.compactStepper('摇杆死区', `${Math.round(this.stickDeadzone * 100)}%`,
                () => this.onDeadzoneDelta(-0.02), () => this.onDeadzoneDelta(0.02))

              Row() {
                Text('按键触觉反馈')
                  .fontSize(Font.caption)
                  .fontColor(TextToken.secondary)
                  .layoutWeight(1)
                Toggle({ type: ToggleType.Switch, isOn: this.hapticsEnabled })
                  .selectedColor(Semantic.accent)
                  .onChange((v: boolean) => this.onToggleHaptics(v))
              }
              .width('100%')

              Row() {
                Text('浮动动态摇杆')
                  .fontSize(Font.caption)
                  .fontColor(TextToken.secondary)
                  .layoutWeight(1)
                Toggle({ type: ToggleType.Switch, isOn: this.floatingStick })
                  .selectedColor(Semantic.accent)
                  .onChange((v: boolean) => this.onToggleFloatingStick(v))
              }
              .width('100%')

              Button('可视化编辑按键布局')
                .width('100%')
                .height(34)
                .fontSize(Font.caption)
                .fontWeight(FontWeight.Medium)
                .fontColor(TextToken.primary)
                .backgroundColor(Bg.elevated)
                .border({ width: 1, color: Surface.hairlineTop, radius: Radius.md })
                .borderRadius(Radius.md)
                .onClick(() => this.onOpenPadEditor())
            }
            .width('100%')
            .padding(Space.s3)
            .backgroundColor(Bg.card)
            .borderRadius(Radius.md)
            .border({ width: 1, color: Surface.hairlineSoft })

            // Aspect Ratio Card
            Column({ space: Space.s2 }) {
              Text('画面比例')
                .fontSize(Font.caption)
                .fontWeight(FontWeight.Bold)
                .fontColor(TextToken.primary)
                .width('100%')
              Row({ space: Space.s2 }) {
                Button('全屏')
                  .layoutWeight(1).height(30).fontSize(Font.caption)
                  .fontColor(this.aspectMode === 'stretch' ? TextToken.inverse : TextToken.secondary)
                  .backgroundColor(this.aspectMode === 'stretch' ? Semantic.accent : Bg.elevated)
                  .borderRadius(Radius.sm)
                  .onClick(() => this.onSetAspectMode('stretch'))
                Button('16:9')
                  .layoutWeight(1).height(30).fontSize(Font.caption)
                  .fontColor(this.aspectMode === '16:9' ? TextToken.inverse : TextToken.secondary)
                  .backgroundColor(this.aspectMode === '16:9' ? Semantic.accent : Bg.elevated)
                  .borderRadius(Radius.sm)
                  .onClick(() => this.onSetAspectMode('16:9'))
                Button('4:3')
                  .layoutWeight(1).height(30).fontSize(Font.caption)
                  .fontColor(this.aspectMode === '4:3' ? TextToken.inverse : TextToken.secondary)
                  .backgroundColor(this.aspectMode === '4:3' ? Semantic.accent : Bg.elevated)
                  .borderRadius(Radius.sm)
                  .onClick(() => this.onSetAspectMode('4:3'))
                Button('21:9')
                  .layoutWeight(1).height(30).fontSize(Font.caption)
                  .fontColor(this.aspectMode === '21:9' ? TextToken.inverse : TextToken.secondary)
                  .backgroundColor(this.aspectMode === '21:9' ? Semantic.accent : Bg.elevated)
                  .borderRadius(Radius.sm)
                  .onClick(() => this.onSetAspectMode('21:9'))
              }
              .width('100%')
            }
            .width('100%')
            .padding(Space.s3)
            .backgroundColor(Bg.card)
            .borderRadius(Radius.md)
            .border({ width: 1, color: Surface.hairlineSoft })

            // HUD Corner Card
            Column({ space: Space.s2 }) {
              Text('性能浮窗位置')
                .fontSize(Font.caption)
                .fontWeight(FontWeight.Bold)
                .fontColor(TextToken.primary)
                .width('100%')
              Row({ space: Space.s2 }) {
                Button('停靠左上')
                  .layoutWeight(1).height(30).fontSize(Font.caption)
                  .fontColor(!this.hudRightCorner ? TextToken.inverse : TextToken.secondary)
                  .backgroundColor(!this.hudRightCorner ? Semantic.accent : Bg.elevated)
                  .borderRadius(Radius.sm)
                  .onClick(() => this.onSetHudCorner(false))
                Button('停靠右上')
                  .layoutWeight(1).height(30).fontSize(Font.caption)
                  .fontColor(this.hudRightCorner ? TextToken.inverse : TextToken.secondary)
                  .backgroundColor(this.hudRightCorner ? Semantic.accent : Bg.elevated)
                  .borderRadius(Radius.sm)
                  .onClick(() => this.onSetHudCorner(true))
              }
              .width('100%')
            }
            .width('100%')
            .padding(Space.s3)
            .backgroundColor(Bg.card)
            .borderRadius(Radius.md)
            .border({ width: 1, color: Surface.hairlineSoft })

            // Safe Exit
            Button('退出游戏')
              .width('100%')
              .height(40)
              .fontSize(Font.label)
              .fontWeight(FontWeight.Bold)
              .fontColor(Semantic.danger)
              .backgroundColor(Semantic.dangerSoft)
              .border({ width: 1, color: Semantic.danger, radius: Radius.md })
              .borderRadius(Radius.md)
              .margin({ top: 4 })
              .onClick(() => this.onRequestExit())
          }
          .padding(Space.s4)
        }
        .width(320)
        .height('100%')
        .backgroundColor(Bg.drawerGlass)
        .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
        .border({ width: { left: 1 }, color: Surface.hairlineTop })
        .transition(TransitionEffect.move(TransitionEdge.END)
          .animation({ duration: 200, curve: Curve.FastOutSlowIn }))
      }
      .width('100%')
      .height('100%')
    }
  }
}
