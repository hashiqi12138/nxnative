/*
 * ImportBanner.ets - Frosted glass progress strip under the TopBar (Phase 2).
 */

import { Surface, Semantic, Text as TextToken, Font, Motion, Space, Z, Radius } from '../theme/Tokens';
import { ImportStatus } from '../pages/GameLibrary';

@Component
export struct ImportBanner {
  @Prop percent: number = 0;
  @Prop gameName: string = '';

  build() {
    Column({ space: 4 }) {
      Row({ space: Space.s2 }) {
        Circle({ width: 7, height: 7 })
          .fill(Semantic.accent)
        Text(`正在导入 ${this.gameName}`)
          .fontSize(Font.caption)
          .fontWeight(FontWeight.Medium)
          .fontColor(TextToken.primary)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .layoutWeight(1)
        Text(`${this.percent}%`)
          .fontSize(Font.caption)
          .fontWeight(FontWeight.Bold)
          .fontColor(Semantic.accent)
      }
      .width('100%')

      Row() {
        Column()
          .layoutWeight(Math.max(1, this.percent))
          .height(3)
          .linearGradient({
            angle: 0,
            colors: [[Semantic.accent, 0.0], [Semantic.accentHover, 1.0]]
          })
          .borderRadius({ topLeft: Radius.full, bottomLeft: Radius.full })
        Column()
          .layoutWeight(Math.max(1, 100 - this.percent))
          .height(3)
          .backgroundColor('rgba(255,255,255,0.08)')
          .borderRadius({ topRight: Radius.full, bottomRight: Radius.full })
      }
      .width('100%')
    }
    .width('100%')
    .padding({ left: Space.s5, right: Space.s5, top: 6, bottom: 6 })
    .backgroundColor(Surface.glassBar)
    .border({ width: { bottom: 1 }, color: Surface.hairlineSoft })
    .zIndex(Z.sticky)
    .animation({ duration: Motion.duration(Motion.base), curve: Motion.curve })
  }
}

export function importBannerVisible(): boolean {
  return ImportStatus.active;
}
