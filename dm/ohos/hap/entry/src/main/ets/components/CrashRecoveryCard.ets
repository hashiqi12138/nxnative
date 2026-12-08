/*
 * CrashRecoveryCard.ets — compact floating post-crash pill for LibraryPage.
 *
 * Anchored unobtrusively without spanning the full screen width or pushing the game grid down.
 */

import { Surface, Text as TextToken, Semantic, Space, Font, Radius } from '../theme/Tokens';
import { CrashInfo } from '../common/DiagReport';

@Component
export struct CrashRecoveryCard {
  @Prop crash: CrashInfo | null = null;
  onExport: () => void = () => {};
  onDismiss: () => void = () => {};

  build() {
    if (this.crash !== null) {
      Row({ space: Space.s3 }) {
        Circle({ width: 8, height: 8 })
          .fill(Semantic.warning)

        Column({ space: 1 }) {
          Text(`异常退出 · ${this.crash.gameName || this.crash.titleId}`)
            .fontSize(Font.caption)
            .fontWeight(FontWeight.Medium)
            .fontColor(TextToken.primary)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Text(this.crash.signal ? `${this.crash.signal} ${this.crash.pc}` : '可导出存档与现场日志')
            .fontSize(Font.micro)
            .fontColor(TextToken.secondary)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
        }
        .constraintSize({ maxWidth: 220 })
        .alignItems(HorizontalAlign.Start)

        Button('上报 / 导出')
          .fontSize(Font.caption)
          .fontWeight(FontWeight.Medium)
          .fontColor(TextToken.inverse)
          .backgroundColor(Semantic.warning)
          .borderRadius(Radius.full)
          .height(28)
          .padding({ left: 10, right: 10 })
          .onClick(() => this.onExport())

        Button('忽略')
          .fontSize(Font.caption)
          .fontColor(TextToken.secondary)
          .backgroundColor('rgba(255,255,255,0.08)')
          .borderRadius(Radius.full)
          .height(28)
          .padding({ left: 10, right: 10 })
          .onClick(() => this.onDismiss())
      }
      .padding({ left: Space.s3, right: Space.s2, top: 6, bottom: 6 })
      .backgroundColor(Surface.glassDark)
      .backgroundBlurStyle(BlurStyle.Thin, { colorMode: ThemeColorMode.DARK })
      .border({ width: 1, color: 'rgba(245,158,11,0.42)', radius: Radius.full })
      .borderRadius(Radius.full)
      .shadow({ radius: 18, color: 'rgba(0,0,0,0.45)', offsetX: 0, offsetY: 6 })
    }
  }
}
