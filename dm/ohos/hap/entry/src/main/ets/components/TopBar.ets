/*
 * TopBar.ets - NXOHOS frosted glass console header (Phase 2).
 * Dual-accent brand mark on the left, segmented Library / Downloads / Gallery switcher,
 * and unclipped Settings + Add Game pills on the right. Uses BlurStyle.Thin + hairline border
 * so scrolled cards never clip harshly behind the bar.
 */

import { Bg, Surface, Control, Text as TextToken, Semantic, Space, Font, Radius, Size, Z } from '../theme/Tokens';

@Component
export struct TopBar {
  @Prop title: string = 'NXOHOS';
  @Prop showAdd: boolean = true;
  @Prop barHeight: number = Size.topBar;
  /** Active top-level tab: 'library' | 'downloads'. */
  @Prop activeTab: string = 'library';
  /** Whether to show the segmented tab switcher. */
  @Prop showTabs: boolean = false;
  /** Active download indicator badge on the Downloads tab. */
  @Prop downloadActive: boolean = false;
  onTabChange: (tab: string) => void = (_tab: string) => {};
  onAdd: () => void = () => {};
  onSettings: () => void = () => {};

  build() {
    Row({ space: Space.s3 }) {
      // Brand mark: dual-accent console split pill (Switch 1 Cyan / Switch 2 Coral)
      Row({ space: Space.s2 }) {
        Column({ space: 2 }) {
          Column()
            .width(6)
            .height(10)
            .borderRadius({ topLeft: Radius.full, topRight: Radius.full, bottomLeft: 2, bottomRight: 2 })
            .backgroundColor(Semantic.accent)
          Column()
            .width(6)
            .height(10)
            .borderRadius({ topLeft: 2, topRight: 2, bottomLeft: Radius.full, bottomRight: Radius.full })
            .backgroundColor(Semantic.coral)
        }
        Text(this.title)
          .fontSize(Font.title)
          .fontColor(TextToken.primary)
          .fontWeight(FontWeight.Bold)
          .letterSpacing(1.2)
      }
      .alignItems(VerticalAlign.Center)

      if (this.showTabs) {
        Row({ space: 4 }) {
          Button('游戏库')
            .fontSize(Font.label)
            .fontWeight(this.activeTab === 'library' ? FontWeight.Bold : FontWeight.Regular)
            .fontColor(this.activeTab === 'library' ? TextToken.inverse : TextToken.secondary)
            .backgroundColor(this.activeTab === 'library' ? Semantic.accent : 'rgba(0,0,0,0)')
            .borderRadius(Radius.full)
            .height(32)
            .padding({ left: Space.s4, right: Space.s4 })
            .onClick(() => this.onTabChange('library'))

          Button() {
            Row({ space: 6 }) {
              Text('下载库')
                .fontSize(Font.label)
                .fontWeight(this.activeTab === 'downloads' ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.activeTab === 'downloads' ? TextToken.inverse : TextToken.secondary)
              if (this.downloadActive) {
                Circle({ width: 6, height: 6 })
                  .fill(this.activeTab === 'downloads' ? TextToken.inverse : Semantic.coral)
              }
            }
            .alignItems(VerticalAlign.Center)
          }
          .backgroundColor(this.activeTab === 'downloads' ? Semantic.accent : 'rgba(0,0,0,0)')
          .borderRadius(Radius.full)
          .height(32)
          .padding({ left: Space.s4, right: Space.s4 })
          .onClick(() => this.onTabChange('downloads'))
        }
        .padding(3)
        .backgroundColor(Control.pillBg)
        .borderRadius(Radius.full)
        .border({ width: 1, color: Control.pillBorder })
        .margin({ left: Space.s3 })
      }

      Blank()

      // Low-profile secondary utility actions (Import + Settings)
      if (this.showAdd) {
        Button() {
          Row({ space: 5 }) {
            Text('+')
              .fontSize(Font.body)
              .fontWeight(FontWeight.Medium)
              .fontColor(TextToken.primary)
            Text('导入')
              .fontSize(Font.label)
              .fontColor(TextToken.secondary)
          }
          .alignItems(VerticalAlign.Center)
        }
        .backgroundColor(Control.pillBg)
        .border({ width: 1, color: Control.pillBorder, radius: Radius.full })
        .borderRadius(Radius.full)
        .height(34)
        .padding({ left: 12, right: 14 })
        .onClick(() => this.onAdd())
        .accessibilityText('导入游戏')
        .accessibilityRole(AccessibilityRoleType.BUTTON)
      }

      Button('设置')
        .fontSize(Font.label)
        .fontColor(TextToken.secondary)
        .backgroundColor(Control.pillBg)
        .border({ width: 1, color: Control.pillBorder, radius: Radius.full })
        .borderRadius(Radius.full)
        .height(34)
        .padding({ left: 14, right: 14 })
        .onClick(() => this.onSettings())
        .accessibilityText('设置')
        .accessibilityRole(AccessibilityRoleType.BUTTON)
    }
    .width('100%')
    .height(this.barHeight)
    .padding({ left: Space.s6, right: Space.s6 })
    .backgroundColor(Surface.glassBar)
    .backgroundBlurStyle(BlurStyle.Thin, { colorMode: ThemeColorMode.DARK })
    .border({ width: { bottom: 1 }, color: Surface.hairlineSoft })
    .zIndex(Z.sticky)
  }
}
