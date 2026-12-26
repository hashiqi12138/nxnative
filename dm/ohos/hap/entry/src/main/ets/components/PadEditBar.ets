/*
 * PadEditBar.ets - Slim floating top toolbar for virtual gamepad layout editing (Phase 2).
 *
 * Replaces the oversized 420x300 panel in Index.ets and fixes the top-left coordinate hit-test
 * exclusion bug by letting ArkUI route touches naturally to this bar above the Canvas.
 */

import { Bg, Surface, Text as TextToken, Semantic, Space, Font, Radius } from '../theme/Tokens';

@Component
export struct PadEditBar {
  @Prop visible: boolean = false;
  @Prop padOpacity: number = 1.0;
  @Prop padScale: number = 1.0;
  @Prop stickDeadzone: number = 0.06;
  @Prop activeZoneLabel: string = '';
  onOpacityDelta: (delta: number) => void = (_d: number) => {};
  onScaleDelta: (delta: number) => void = (_d: number) => {};
  onDeadzoneDelta: (delta: number) => void = (_d: number) => {};
  onReset: () => void = () => {};
  onDone: () => void = () => {};

  @Builder
  miniStepper(title: string, value: string, onMinus: () => void, onPlus: () => void) {
    Row({ space: 4 }) {
      Text(title)
        .fontSize(Font.micro)
        .fontColor(TextToken.tertiary)
      Button('−')
        .fontSize(Font.caption)
        .fontColor(TextToken.primary)
        .backgroundColor('rgba(255,255,255,0.09)')
        .borderRadius(Radius.full)
        .width(26)
        .height(26)
        .padding(0)
        .onClick(onMinus)
      Text(value)
        .fontSize(Font.caption)
        .fontWeight(FontWeight.Medium)
        .fontColor(TextToken.primary)
        .width(38)
        .textAlign(TextAlign.Center)
      Button('+')
        .fontSize(Font.caption)
        .fontColor(TextToken.primary)
        .backgroundColor('rgba(255,255,255,0.09)')
        .borderRadius(Radius.full)
        .width(26)
        .height(26)
        .padding(0)
        .onClick(onPlus)
    }
    .alignItems(VerticalAlign.Center)
  }

  build() {
    if (this.visible) {
      Column() {
        Column({ space: 4 }) {
          Row({ space: Space.s3 }) {
            this.miniStepper('透明', `${Math.round(this.padOpacity * 100)}%`,
              () => this.onOpacityDelta(-0.1), () => this.onOpacityDelta(0.1))
            this.miniStepper('大小', `${this.padScale.toFixed(2)}×`,
              () => this.onScaleDelta(-0.05), () => this.onScaleDelta(0.05))
            this.miniStepper('死区', `${Math.round(this.stickDeadzone * 100)}%`,
              () => this.onDeadzoneDelta(-0.02), () => this.onDeadzoneDelta(0.02))

            Button('重置')
              .fontSize(Font.caption)
              .fontColor(TextToken.secondary)
              .backgroundColor('rgba(255,255,255,0.08)')
              .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
              .borderRadius(Radius.full)
              .height(28)
              .padding({ left: 10, right: 10 })
              .onClick(() => this.onReset())

            Button('完成')
              .fontSize(Font.caption)
              .fontWeight(FontWeight.Bold)
              .fontColor('#05070B')
              .backgroundColor('#F8FAFC')
              .borderRadius(Radius.full)
              .height(28)
              .padding({ left: 14, right: 14 })
              .onClick(() => this.onDone())
          }
          .padding({ left: Space.s4, right: Space.s4, top: 8, bottom: 8 })
          .backgroundColor(Surface.glassDark)
          .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
          .borderRadius(Radius.full)
          .border({ width: 1, color: Surface.hairlineTop, radius: Radius.full })
          .shadow({ radius: 20, color: 'rgba(0,0,0,0.50)', offsetX: 0, offsetY: 6 })

          Text(this.activeZoneLabel.length > 0
            ? `正在调整：${this.activeZoneLabel} · 拖动移动 / 双指捏合缩放`
            : '拖动虚拟按键移动位置 · 双指捏合调整大小')
            .fontSize(Font.micro)
            .fontColor(TextToken.secondary)
            .padding({ left: 10, right: 10, top: 2, bottom: 2 })
            .backgroundColor(Surface.pillBg)
            .borderRadius(Radius.full)
        }
        .alignItems(HorizontalAlign.Center)
      }
      .width('100%')
      .height('100%')
      .justifyContent(FlexAlign.Start)
      .alignItems(HorizontalAlign.Center)
      .padding({ top: 10 })
      .hitTestBehavior(HitTestMode.Transparent)
    }
  }
}
