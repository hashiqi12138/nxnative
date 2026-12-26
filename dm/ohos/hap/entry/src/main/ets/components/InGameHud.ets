/*
 * InGameHud.ets — Prototype-matched corner-anchored menu pill (nx2ohos_prototype.html .launch-hud).
 *
 * Docks on the opposite side of DiagHud (top-right when FPS is top-left, top-left when FPS is top-right),
 * matching the exact 26vp height, frosted dark glass, crisp 3-bar hamburger glyph, and zero center overlap.
 */

import { Radius } from '../theme/Tokens';

@Component
export struct InGameHud {
  @Prop visible: boolean = true;
  @Prop recording: boolean = false;
  @Prop fpsVisible: boolean = false;
  /** When DiagHud sits on the right corner, menu yields cleanly to the left corner so they never collide. */
  @Prop hudRightCorner: boolean = false;
  @Prop hudMode: number = 0;
  @Prop fpsNow: number = 0;
  @Prop fpsAvgMs: number = 0;
  @Prop fpsAvg10: number = 0;
  @Prop frameNumber: number = 0;
  onOpenMenu: () => void = () => {};
  onCycleHud: () => void = () => {};

  build() {
    if (this.visible) {
      Row({ space: 6 }) {
        // Minimal 3-bar hamburger icon (native rects — zero emoji variance)
        Column({ space: 2.5 }) {
          Column().width(11).height(1.4).borderRadius(1).backgroundColor('rgba(248,250,252,0.88)')
          Column().width(11).height(1.4).borderRadius(1).backgroundColor('rgba(248,250,252,0.88)')
          Column().width(11).height(1.4).borderRadius(1).backgroundColor('rgba(248,250,252,0.88)')
        }
        .alignItems(HorizontalAlign.Center)
        .justifyContent(FlexAlign.Center)

        Text('菜单')
          .fontSize(11)
          .fontWeight(FontWeight.Medium)
          .fontColor('#FFFFFF')

        if (this.recording) {
          Circle({ width: 5.5, height: 5.5 })
            .fill('#FB7185')
        }
      }
      .height(26)
      .padding({ left: 12, right: 12 })
      .backgroundColor('rgba(6,9,16,0.72)')
      .backgroundBlurStyle(BlurStyle.Thin, { colorMode: ThemeColorMode.DARK })
      .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
      .borderRadius(Radius.full)
      .alignItems(VerticalAlign.Center)
      .position(this.hudRightCorner ? { left: 18, top: 6 } : { right: 18, top: 6 })
      .onClick(() => this.onOpenMenu())
      .accessibilityText('菜单')
      .accessibilityRole(AccessibilityRoleType.BUTTON)
    }
  }
}
