/*
 * AddGameCard.ets - Frosted glass "add a game" tile matching GameCard height.
 */

import { Surface, Text as TextToken, Semantic, Space, Font, Radius, Motion, Size } from '../theme/Tokens';

@Component
export struct AddGameCard {
  @Prop coverSize: number = Size.cardCoverLandscape;
  @Prop focused: boolean = false;
  @State pressed: boolean = false;
  onActivate: () => void = () => {};

  build() {
    Column({ space: 6 }) {
      Column({ space: Space.s2 }) {
        Text('+')
          .fontSize(Math.round(this.coverSize * 0.24))
          .fontColor(this.focused ? Semantic.accent : TextToken.secondary)
          .fontWeight(FontWeight.Lighter)
          .lineHeight(Math.round(this.coverSize * 0.24) * 1.1)
      }
      .width(this.coverSize)
      .height(this.coverSize)
      .flexShrink(0)
      .justifyContent(FlexAlign.Center)
      .alignItems(HorizontalAlign.Center)
      .backgroundColor(Surface.glassCard)
      .borderRadius(Radius.cover)
      .border({
        width: this.focused ? Size.focusRing : 1,
        color: this.focused ? Semantic.accent : Surface.hairlineTop,
        radius: Radius.cover,
        style: BorderStyle.Dashed
      })
      .shadow(this.focused
        ? { radius: 22, color: Semantic.accentGlow, offsetX: 0, offsetY: 6 }
        : { radius: 0, color: 'rgba(0,0,0,0)', offsetX: 0, offsetY: 0 })

      Column({ space: 2 }) {
        Text('添加游戏')
          .fontSize(Font.label)
          .fontWeight(FontWeight.Medium)
          .fontColor(TextToken.secondary)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .width(this.coverSize)
          .textAlign(TextAlign.Center)
        Text('选择 .nxpk 游戏包')
          .fontSize(Font.caption)
          .fontColor(TextToken.tertiary)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .width(this.coverSize)
          .textAlign(TextAlign.Center)
      }
      .width(this.coverSize)
      .alignItems(HorizontalAlign.Center)
    }
    .width(this.coverSize)
    .height(this.coverSize + 60)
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
