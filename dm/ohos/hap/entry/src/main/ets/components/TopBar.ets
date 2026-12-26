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
  /** Optional newer release tag (e.g. '0.9.0') shown as a quiet top-right capsule pill. */
  @Prop updateVersion: string = '';
  /** Whether to show the subtle replay-guide '?' circle button. */
  @Prop showGuide: boolean = false;
  onTabChange: (tab: string) => void = (_tab: string) => {};
  onAdd: () => void = () => {};
  onSettings: () => void = () => {};
  onOpenUpdate: () => void = () => {};
  onOpenGuide: () => void = () => {};

  build() {
    Stack({ alignContent: Alignment.Center }) {
      // Left brand + right action cluster
      Row({ space: Space.s2 }) {
        // Brand mark: real app icon with quiet NXOHOS wordmark
        Row({ space: Space.s2 }) {
          Image($r('app.media.startIcon'))
            .width(26)
            .height(26)
            .borderRadius(7)
            .objectFit(ImageFit.Cover)
          Text(this.title)
            .fontSize(13)
            .fontColor(TextToken.primary)
            .fontWeight(FontWeight.Bold)
            .letterSpacing(2.0)
        }
        .alignItems(VerticalAlign.Center)

        Blank()

        // Minimalist luminous in-app update capsule (only when a genuinely newer version exists)
        if (this.updateVersion.length > 0) {
          Button() {
            Row({ space: 6 }) {
              Circle({ width: 6, height: 6 })
                .fill(Semantic.accent)
              Text(`v${this.updateVersion} · 可更新`)
                .fontSize(Font.micro)
                .fontWeight(FontWeight.Medium)
                .fontColor('#E0F2FE')
            }
            .alignItems(VerticalAlign.Center)
          }
          .backgroundColor('rgba(56,189,248,0.14)')
          .border({ width: 1, color: 'rgba(56,189,248,0.38)', radius: Radius.full })
          .borderRadius(Radius.full)
          .height(32)
          .padding({ left: 10, right: 12 })
          .onClick(() => this.onOpenUpdate())
          .accessibilityText(`发现新版本 v${this.updateVersion}`)
          .accessibilityRole(AccessibilityRoleType.BUTTON)
        }

        if (this.showGuide) {
          Button('?')
            .fontSize(Font.label)
            .fontWeight(FontWeight.Medium)
            .fontColor(TextToken.secondary)
            .backgroundColor(Control.pillBg)
            .border({ width: 1, color: Control.pillBorder, radius: Radius.full })
            .borderRadius(Radius.full)
            .width(32)
            .height(32)
            .padding(0)
            .onClick(() => this.onOpenGuide())
            .accessibilityText('新手引导')
            .accessibilityRole(AccessibilityRoleType.BUTTON)
        }

        if (this.showAdd) {
          Button('+')
            .fontSize(18)
            .fontWeight(FontWeight.Regular)
            .fontColor(TextToken.primary)
            .backgroundColor(Control.pillBg)
            .border({ width: 1, color: Control.pillBorder, radius: Radius.full })
            .borderRadius(Radius.full)
            .width(32)
            .height(32)
            .padding(0)
            .onClick(() => this.onAdd())
            .accessibilityText('导入游戏')
            .accessibilityRole(AccessibilityRoleType.BUTTON)
        }
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      // Dead-center segmented tab capsule matching v3 prototype
      if (this.showTabs) {
        Row({ space: 2 }) {
          Button('游戏库')
            .fontSize(Font.caption)
            .fontWeight(this.activeTab === 'library' ? FontWeight.Bold : FontWeight.Medium)
            .fontColor(this.activeTab === 'library' ? TextToken.primary : TextToken.secondary)
            .backgroundColor(this.activeTab === 'library' ? 'rgba(255,255,255,0.14)' : 'rgba(0,0,0,0)')
            .border({ width: this.activeTab === 'library' ? 1 : 0, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
            .borderRadius(Radius.full)
            .height(30)
            .padding({ left: Space.s4, right: Space.s4 })
            .onClick(() => this.onTabChange('library'))

          Button() {
            Row({ space: 6 }) {
              Text('下载库')
                .fontSize(Font.caption)
                .fontWeight(this.activeTab === 'downloads' ? FontWeight.Bold : FontWeight.Medium)
                .fontColor(this.activeTab === 'downloads' ? TextToken.primary : TextToken.secondary)
              if (this.downloadActive) {
                Circle({ width: 6, height: 6 })
                  .fill(Semantic.accent)
              }
            }
            .alignItems(VerticalAlign.Center)
          }
          .backgroundColor(this.activeTab === 'downloads' ? 'rgba(255,255,255,0.14)' : 'rgba(0,0,0,0)')
          .border({ width: this.activeTab === 'downloads' ? 1 : 0, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
          .borderRadius(Radius.full)
          .height(30)
          .padding({ left: Space.s4, right: Space.s4 })
          .onClick(() => this.onTabChange('downloads'))

          Button('设置')
            .fontSize(Font.caption)
            .fontWeight(FontWeight.Medium)
            .fontColor(TextToken.secondary)
            .backgroundColor('rgba(0,0,0,0)')
            .borderRadius(Radius.full)
            .height(30)
            .padding({ left: Space.s4, right: Space.s4 })
            .onClick(() => this.onSettings())
            .accessibilityText('设置')
            .accessibilityRole(AccessibilityRoleType.BUTTON)
        }
        .padding(3)
        .backgroundColor(Control.pillBg)
        .borderRadius(Radius.full)
        .border({ width: 1, color: 'rgba(255,255,255,0.08)' })
      }
    }
    .width('100%')
    .height(this.barHeight)
    .padding({ left: 48, right: 48 })
    .backgroundColor('rgba(0,0,0,0)')
    .zIndex(Z.sticky)
  }
}
