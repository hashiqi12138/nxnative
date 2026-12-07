/*
 * EmptyState.ets - Obsidian Console Glass dual-path onboarding state (Phase 2).
 */

import { Bg, Surface, Text as TextToken, Semantic, Space, Font, Radius, Size } from '../theme/Tokens';

@Component
export struct EmptyState {
  onAdd: () => void = () => {};
  onGuide: () => void = () => {};

  build() {
    Column({ space: Space.s4 }) {
      Column({ space: 6 }) {
        Row({ space: 8 }) {
          Column().width(10).height(10).borderRadius(Radius.full).backgroundColor(Semantic.accent)
          Column().width(10).height(10).borderRadius(Radius.full).backgroundColor(Semantic.coral)
        }
        Text('开始你的原生主机游戏库')
          .fontSize(Font.heroTitle)
          .fontWeight(FontWeight.Bold)
          .fontColor(TextToken.primary)
          .textAlign(TextAlign.Center)
        Text('导入单个 .nxpk 游戏包，或连接局域网 pack_server 极速流式下载')
          .fontSize(Font.label)
          .fontColor(TextToken.secondary)
          .textAlign(TextAlign.Center)
      }
      .alignItems(HorizontalAlign.Center)

      Row({ space: Space.s4 }) {
        // Primary card: local .nxpk import
        Column({ space: Space.s2 }) {
          Text('本地导入')
            .fontSize(Font.body)
            .fontWeight(FontWeight.Bold)
            .fontColor(TextToken.primary)
          Text('从手机文件管理器选择 .nxpk 容器，支持 Switch 1 与 Switch 2')
            .fontSize(Font.caption)
            .fontColor(TextToken.secondary)
            .textAlign(TextAlign.Center)
          Button('选择游戏包')
            .fontSize(Font.label)
            .fontWeight(FontWeight.Bold)
            .fontColor(TextToken.inverse)
            .backgroundColor(Semantic.accent)
            .borderRadius(Radius.full)
            .height(Size.buttonMd)
            .padding({ left: Space.s5, right: Space.s5 })
            .margin({ top: Space.s2 })
            .onClick(() => this.onAdd())
        }
        .layoutWeight(1)
        .padding(Space.s4)
        .backgroundColor(Surface.glassCard)
        .borderRadius(Radius.lg)
        .border({ width: 1, color: Semantic.accentGlow, radius: Radius.lg })
        .alignItems(HorizontalAlign.Center)

        // Secondary card: LAN download library
        Column({ space: Space.s2 }) {
          Text('局域网下载')
            .fontSize(Font.body)
            .fontWeight(FontWeight.Bold)
            .fontColor(TextToken.primary)
          Text('连接电脑端 pack_server，支持 HTTP Range 断点续传与增量更新')
            .fontSize(Font.caption)
            .fontColor(TextToken.secondary)
            .textAlign(TextAlign.Center)
          Button('前往下载库 →')
            .fontSize(Font.label)
            .fontColor(TextToken.primary)
            .backgroundColor(Bg.card)
            .border({ width: 1, color: Surface.hairlineTop, radius: Radius.full })
            .borderRadius(Radius.full)
            .height(Size.buttonMd)
            .padding({ left: Space.s5, right: Space.s5 })
            .margin({ top: Space.s2 })
            .onClick(() => this.onGuide())
        }
        .layoutWeight(1)
        .padding(Space.s4)
        .backgroundColor(Surface.glassCard)
        .borderRadius(Radius.lg)
        .border({ width: 1, color: Surface.hairlineTop, radius: Radius.lg })
        .alignItems(HorizontalAlign.Center)
      }
      .width('100%')
      .constraintSize({ maxWidth: 620 })
    }
    .width('100%')
    .padding({ left: Space.s5, right: Space.s5 })
    .alignItems(HorizontalAlign.Center)
    .justifyContent(FlexAlign.Center)
    .accessibilityGroup(true)
    .accessibilityText('还没有游戏。导入一个游戏包就可以开始玩了。')
  }
}
