/*
 * InGameHud.ets - Non-intrusive top-center dynamic menu capsule + corner-anchored telemetry pill.
 *
 * Uses Alignment.TopEnd / Alignment.TopStart + margins (eliminating brittle x: '84%' positioning)
 * and calls zero NAPI methods directly (state fed by Index.ets from existing getFps/frameNumber).
 */

import { Surface, Text as TextToken, Semantic, Space, Font, Radius } from '../theme/Tokens';

@Component
export struct InGameHud {
  @Prop visible: boolean = true;
  @Prop recording: boolean = false;
  @Prop fpsVisible: boolean = true;
  @Prop hudRightCorner: boolean = true;
  /** 0 = compact (fps + ms), 1 = extended (fps + 10s avg + ms + frame#). */
  @Prop hudMode: number = 0;
  @Prop fpsNow: number = 0;
  @Prop fpsAvgMs: number = 0;
  @Prop fpsAvg10: number = 0;
  @Prop frameNumber: number = 0;
  onOpenMenu: () => void = () => {};
  onCycleHud: () => void = () => {};

  private fpsColor(): string {
    if (this.fpsNow >= 55) return Semantic.success;
    if (this.fpsNow >= 25) return Semantic.accent;
    return Semantic.warning;
  }

  build() {
    if (this.visible) {
      Stack({ alignContent: Alignment.Top }) {
        // Top-center low-profile dynamic capsule
        Row({ space: 6 }) {
          Column()
            .width(14)
            .height(3)
            .borderRadius(Radius.full)
            .backgroundColor('rgba(241,245,249,0.55)')
          Text('菜单')
            .fontSize(Font.micro)
            .fontWeight(FontWeight.Medium)
            .fontColor(TextToken.primary)
          if (this.recording) {
            Circle({ width: 6, height: 6 })
              .fill(Semantic.coral)
          }
        }
        .height(24)
        .padding({ left: 12, right: 12 })
        .backgroundColor(Surface.pillBg)
        .backgroundBlurStyle(BlurStyle.Thin, { colorMode: ThemeColorMode.DARK })
        .border({ width: 1, color: Surface.hairlineTop, radius: Radius.full })
        .borderRadius(Radius.full)
        .margin({ top: 6 })
        .onClick(() => this.onOpenMenu())
        .accessibilityText('菜单')
        .accessibilityRole(AccessibilityRoleType.BUTTON)

        // Corner-anchored telemetry pill (never clips off-screen)
        if (this.fpsVisible) {
          Row({ space: 6 }) {
            Circle({ width: 6, height: 6 })
              .fill(this.fpsColor())
            if (this.hudMode === 1) {
              Text(`${this.fpsNow} fps · 10s ${this.fpsAvg10} · ${this.fpsAvgMs} ms · F#${this.frameNumber}`)
                .fontSize(Font.micro)
                .fontWeight(FontWeight.Medium)
                .fontColor(TextToken.primary)
            } else {
              Text(`${this.fpsNow} fps · ${this.fpsAvgMs} ms`)
                .fontSize(Font.micro)
                .fontWeight(FontWeight.Medium)
                .fontColor(this.fpsColor())
            }
          }
          .height(24)
          .padding({ left: 10, right: 10 })
          .backgroundColor(Surface.pillBg)
          .backgroundBlurStyle(BlurStyle.Thin, { colorMode: ThemeColorMode.DARK })
          .border({ width: 1, color: Surface.hairlineSoft, radius: Radius.full })
          .borderRadius(Radius.full)
          .position(this.hudRightCorner ? { right: 12, top: 6 } : { left: 12, top: 6 })
          .onClick(() => this.onCycleHud())
        }
      }
      .width('100%')
      .height(36)
      .hitTestBehavior(HitTestMode.Transparent)
      .position({ left: 0, top: 0 })
    }
  }
}
