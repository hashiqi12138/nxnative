/*
 * AddGameCard.ets - Frosted glass "add a game" tile matching GameCard height.
 */

import { Surface, Text as TextToken, Semantic, Space, Font, Radius, Motion, Size } from '../theme/Tokens';

@Component
export struct AddGameCard {
  @Prop coverSize: number = Size.cardCoverLandscape;
  @Prop focused: boolean = false;
  @Prop dockCompact: boolean = false;
  @State pressed: boolean = false;
  onActivate: () => void = () => {};

  private squircleRadius(): number {
    return Math.round(this.coverSize * 0.22);
  }

  build() {
    Column({ space: 8 }) {
      Column({ space: Space.s2 }) {
        Text('+')
          .fontSize(Math.round(this.coverSize * 0.24))
          .fontColor(this.focused ? TextToken.primary : TextToken.secondary)
          .fontWeight(FontWeight.Lighter)
          .lineHeight(Math.round(this.coverSize * 0.24) * 1.1)
      }
      .width(this.coverSize)
      .height(this.coverSize)
      .flexShrink(0)
      .justifyContent(FlexAlign.Center)
      .alignItems(HorizontalAlign.Center)
      .backgroundColor('rgba(255,255,255,0.04)')
      .borderRadius(this.squircleRadius())
      .border({
        width: this.focused ? Size.focusRing : 1,
        color: this.focused ? 'rgba(255,255,255,0.85)' : 'rgba(255,255,255,0.20)',
        radius: this.squircleRadius(),
        style: BorderStyle.Dashed
      })
      .shadow(this.focused
        ? { radius: 22, color: Semantic.accentGlow, offsetX: 0, offsetY: 6 }
        : { radius: 0, color: 'rgba(0,0,0,0)', offsetX: 0, offsetY: 0 })

      Column({ space: 2 }) {
        Text('添加游戏')
          .fontSize(this.dockCompact ? Font.caption : Font.caption + 1)
          .fontWeight(FontWeight.Medium)
          .fontColor(TextToken.secondary)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .width(this.dockCompact ? this.coverSize + 14 : this.coverSize)
          .textAlign(TextAlign.Center)
        if (!this.dockCompact) {
          Text('导入 .nxpk')
            .fontSize(Font.micro + 1)
            .fontColor(TextToken.tertiary)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .width(this.coverSize)
            .textAlign(TextAlign.Center)
        }
      }
      .width(this.dockCompact ? this.coverSize + 14 : this.coverSize)
      .alignItems(HorizontalAlign.Center)
      .opacity(this.dockCompact ? (this.focused ? 1 : 0) : 1)
    }
    .width(this.dockCompact ? Math.round(this.coverSize * 1.24) + 10 : this.coverSize)
    .height(this.dockCompact ? Math.round(this.coverSize * 1.22) + 22 : this.coverSize + 48)
    .justifyContent(FlexAlign.End)
    .alignItems(HorizontalAlign.Center)
    .scale({
      x: this.pressed ? Motion.scalePress : (this.focused ? Motion.scaleFocus : 1),
      y: this.pressed ? Motion.scalePress : (this.focused ? Motion.scaleFocus : 1)
    })
    .animation({ duration: Motion.duration(Motion.base), curve: Motion.curve })
    .onClick(() => this.onActivate())
    .onTouch((e: TouchEvent) => {
      if (e.type === TouchType.Down) this.pressed = true;
      else if (e.type === TouchType.Up || e.type === TouchType.Cancel) this.pressed = false;
    })
    .accessibilityText('添加游戏')
    .accessibilityRole(AccessibilityRoleType.BUTTON)
  }
}
