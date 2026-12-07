/*
 * CrashRecoveryCard.ets — non-blocking post-crash banner for LibraryPage (P0).
 *
 * Shown on next boot when detectUnackedCrash() finds an unacknowledged crash.txt / crash_last.txt.
 * Offers 1-tap diagnostic report export/upload or dismissal.
 */

import { Text as TextToken, Semantic, Space, Font, Radius } from '../theme/Tokens';
import { CrashInfo } from '../common/DiagReport';

@Component
export struct CrashRecoveryCard {
  @Prop crash: CrashInfo | null = null;
  onExport: () => void = () => {};
  onDismiss: () => void = () => {};

  build() {
    if (this.crash !== null) {
      Row({ space: Space.s3 }) {
        Column({ space: 2 }) {
          Text('检测到上次游戏异常退出')
            .fontSize(Font.label)
            .fontWeight(FontWeight.Bold)
            .fontColor(Semantic.warning)
            .width('100%')
            .textAlign(TextAlign.Start)
          Text(this.crash.summary)
            .fontSize(Font.caption)
            .fontColor(TextToken.secondary)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .width('100%')
            .textAlign(TextAlign.Start)
        }
        .layoutWeight(1)
        .alignItems(HorizontalAlign.Start)

        Button('上报 / 导出')
          .fontSize(Font.caption)
          .fontColor(TextToken.inverse)
          .backgroundColor(Semantic.warning)
          .borderRadius(Radius.full)
          .height(32)
          .padding({ left: 12, right: 12 })
          .onClick(() => this.onExport())

        Button('忽略')
          .fontSize(Font.caption)
          .fontColor(TextToken.secondary)
          .backgroundColor('rgba(255,255,255,0.08)')
          .borderRadius(Radius.full)
          .height(32)
          .padding({ left: 10, right: 10 })
          .onClick(() => this.onDismiss())
      }
      .width('100%')
      .padding({ left: Space.s4, right: Space.s4, top: Space.s2, bottom: Space.s2 })
      .margin({ left: Space.s6, right: Space.s6, top: Space.s2 })
      .backgroundColor('rgba(245,158,11,0.14)')
      .border({ width: 1, color: 'rgba(245,158,11,0.45)', radius: Radius.md })
      .borderRadius(Radius.md)
    }
  }
}
