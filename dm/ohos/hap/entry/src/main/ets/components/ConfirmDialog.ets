/*
 * ConfirmDialog.ets — Smoked-obsidian frosted glass confirmation modal (v3 Console OS).
 * Used for game exit (Back key), delete game, cache clear, and save restore.
 */

import { Text as TextToken, Space, Font, Radius, Z } from '../theme/Tokens';

@Component
export struct ConfirmDialog {
  @Prop visible: boolean = false;
  @Prop title: string = '';
  @Prop body: string = '';
  @Prop confirmLabel: string = '确认';
  @Prop cancelLabel: string = '取消';
  @Prop destructive: boolean = false;
  /** Optional 1:1 game icon URI rendered inside the top focus emblem (e.g. exit confirmation). */
  @Prop iconUri: string = '';
  /** Optional custom glyph when iconUri is empty (defaults to '!' for destructive or '•'). */
  @Prop iconGlyph: string = '';
  onConfirm: () => void = () => {};
  onCancel: () => void = () => {};

  build() {
    if (this.visible) {
      Stack({ alignContent: Alignment.Center }) {
        // Deep dimmed frosted scrim
        Column()
          .width('100%')
          .height('100%')
          .backgroundColor('rgba(4,6,12,0.74)')
          .onClick(() => this.onCancel())

        Column({ space: 18 }) {
          // Top recessed emblem well (optional real 1:1 game icon, else machined power/info glyph)
          if (this.iconUri.length > 0) {
            Image(this.iconUri)
              .width(56)
              .height(56)
              .borderRadius(14)
              .objectFit(ImageFit.Cover)
              .border({ width: 1, color: 'rgba(255,255,255,0.20)', radius: 14 })
              .shadow({ radius: 22, color: 'rgba(0,0,0,0.58)', offsetX: 0, offsetY: 8 })
          } else {
            Stack({ alignContent: Alignment.Center }) {
              Circle({ width: 48, height: 48 })
                .fill(this.destructive ? 'rgba(244,63,94,0.12)' : 'rgba(255,255,255,0.07)')
                .stroke(this.destructive ? 'rgba(251,113,133,0.34)' : 'rgba(255,255,255,0.14)')
                .strokeWidth(1)
              Text(this.iconGlyph.length > 0 ? this.iconGlyph : (this.destructive ? '!' : '•'))
                .fontSize(20)
                .fontWeight(FontWeight.Bold)
                .fontColor(this.destructive ? '#FDA4AF' : TextToken.primary)
            }
            .width(48)
            .height(48)
            .borderRadius(Radius.full)
            .shadow(this.destructive
              ? { radius: 20, color: 'rgba(244,63,94,0.24)', offsetX: 0, offsetY: 4 }
              : { radius: 16, color: 'rgba(0,0,0,0.40)', offsetX: 0, offsetY: 4 })
          }

          // Centered title & calm supporting line
          Column({ space: 8 }) {
            Text(this.title)
              .fontSize(19)
              .fontWeight(FontWeight.Bold)
              .fontColor('#FFFFFF')
              .maxLines(2)
              .width('100%')
              .textAlign(TextAlign.Center)

            if (this.body.length > 0) {
              Text(this.body)
                .fontSize(Font.caption + 1)
                .fontColor('rgba(203,213,225,0.72)')
                .lineHeight(20)
                .width('100%')
                .textAlign(TextAlign.Center)
            }
          }
          .width('100%')
          .padding({ left: Space.s2, right: Space.s2 })

          // Balanced full-width dual pill actions (no harsh flat borders)
          Row({ space: 12 }) {
            Button(this.cancelLabel)
              .layoutWeight(1)
              .height(44)
              .fontSize(Font.label - 1)
              .fontWeight(FontWeight.Medium)
              .fontColor('#F1F5F9')
              .backgroundColor('rgba(255,255,255,0.08)')
              .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
              .borderRadius(Radius.full)
              .onClick(() => this.onCancel())

            Button(this.confirmLabel)
              .layoutWeight(1)
              .height(44)
              .fontSize(Font.label - 1)
              .fontWeight(FontWeight.Bold)
              .fontColor(this.destructive ? '#FFE4E6' : '#05070B')
              .linearGradient(this.destructive
                ? {
                    angle: 135,
                    colors: [['rgba(244,63,94,0.34)', 0.0], ['rgba(190,18,60,0.28)', 1.0]]
                  }
                : {
                    angle: 135,
                    colors: [['#FFFFFF', 0.0], ['#E2E8F0', 1.0]]
                  })
              .backgroundColor('rgba(0,0,0,0)')
              .border({
                width: 1,
                color: this.destructive ? 'rgba(251,113,133,0.44)' : 'rgba(255,255,255,0.50)',
                radius: Radius.full
              })
              .borderRadius(Radius.full)
              .shadow(this.destructive
                ? { radius: 20, color: 'rgba(244,63,94,0.22)', offsetX: 0, offsetY: 6 }
                : { radius: 18, color: 'rgba(255,255,255,0.14)', offsetX: 0, offsetY: 6 })
              .onClick(() => this.onConfirm())
          }
          .width('100%')
          .padding({ top: 4 })
        }
        .width('82%')
        .constraintSize({ maxWidth: 400 })
        .padding({ left: 26, right: 26, top: 26, bottom: 24 })
        .linearGradient({
          angle: 160,
          colors: [['rgba(26,32,46,0.94)', 0.0], ['rgba(11,14,22,0.96)', 1.0]]
        })
        .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
        .borderRadius(26)
        .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: 26 })
        .shadow({ radius: 56, color: 'rgba(0,0,0,0.72)', offsetX: 0, offsetY: 18 })
        .alignItems(HorizontalAlign.Center)
        .transition(
          TransitionEffect.OPACITY
            .combine(TransitionEffect.scale({ x: 0.94, y: 0.94 }))
            .animation({ duration: 220, curve: Curve.FastOutSlowIn })
        )
      }
      .width('100%')
      .height('100%')
      .zIndex(Z.modal)
    }
  }
}
