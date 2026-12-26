/*
 * UpdateBanner.ets — In-app update notification strip & release notes modal (Obsidian Console Glass).
 */

import { Bg, Surface, Text as TextToken, Semantic, Space, Font, Radius, Size, Z } from '../theme/Tokens';
import { UpdateRelease } from '../common/AppUpdater';

@Component
export struct UpdateBanner {
  @Prop release: UpdateRelease = {
    version: '',
    tag: '',
    title: '',
    notes: '',
    htmlUrl: '',
    downloadUrl: '',
    publishedAt: ''
  };
  onOpen: () => void = () => {};
  onDismiss: () => void = () => {};

  build() {
    Row({ space: Space.s3 }) {
      Text(`新版本 v${this.release.version}`)
        .fontSize(Font.caption)
        .fontWeight(FontWeight.Bold)
        .fontColor(Semantic.accentHover)
        .backgroundColor(Semantic.accentSoft)
        .border({ width: 1, color: 'rgba(56,189,248,0.42)', radius: Radius.full })
        .borderRadius(Radius.full)
        .padding({ left: Space.s2, right: Space.s2, top: 3, bottom: 3 })

      Text(this.release.title.length > 0 ? `${this.release.title} 现已发布` : `发现新版本 v${this.release.version}`)
        .fontSize(Font.caption)
        .fontColor(TextToken.primary)
        .maxLines(1)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
        .layoutWeight(1)

      Button('查看更新')
        .fontSize(Font.caption)
        .fontWeight(FontWeight.Bold)
        .fontColor('#05070B')
        .backgroundColor('#F8FAFC')
        .borderRadius(Radius.full)
        .height(28)
        .padding({ left: Space.s3, right: Space.s3 })
        .onClick(() => this.onOpen())

      Button('✕')
        .fontSize(Font.caption)
        .fontColor(TextToken.secondary)
        .backgroundColor(Color.Transparent)
        .padding(0)
        .height(28)
        .width(28)
        .onClick(() => this.onDismiss())
    }
    .width('100%')
    .padding({ left: Space.s4, right: Space.s3, top: Space.s2, bottom: Space.s2 })
    .backgroundColor('rgba(14,32,54,0.88)')
    .border({ width: { bottom: 1 }, color: 'rgba(56,189,248,0.30)' })
    .alignItems(VerticalAlign.Center)
    .zIndex(Z.sticky)
  }
}

@Component
export struct UpdateModal {
  @Prop currentVersion: string = '';
  @Prop release: UpdateRelease = {
    version: '',
    tag: '',
    title: '',
    notes: '',
    htmlUrl: '',
    downloadUrl: '',
    publishedAt: ''
  };
  onDownload: () => void = () => {};
  onCopyLink: () => void = () => {};
  onIgnore: () => void = () => {};
  onClose: () => void = () => {};

  build() {
    Stack({ alignContent: Alignment.Center }) {
      Column()
        .width('100%')
        .height('100%')
        .backgroundColor(Bg.overlay)
        .onClick(() => this.onClose())

      Column({ space: Space.s3 }) {
        Row({ space: Space.s2 }) {
          Text('发现新版本')
            .fontSize(Font.caption)
            .fontWeight(FontWeight.Bold)
            .fontColor('#E2E8F0')
            .backgroundColor('rgba(255,255,255,0.09)')
            .border({ width: 1, color: 'rgba(255,255,255,0.16)', radius: Radius.full })
            .borderRadius(Radius.full)
            .padding({ left: Space.s2 + 2, right: Space.s2 + 2, top: 3, bottom: 3 })
          Blank()
          Button('✕')
            .fontSize(Font.label)
            .fontColor(TextToken.secondary)
            .backgroundColor('rgba(255,255,255,0.08)')
            .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
            .borderRadius(Radius.full)
            .padding(0)
            .height(34)
            .width(34)
            .onClick(() => this.onClose())
        }.width('100%')

        Column({ space: 4 }) {
          Text(this.release.title.length > 0 ? this.release.title : `NXOHOS v${this.release.version}`)
            .fontSize(Font.title)
            .fontWeight(FontWeight.Bold)
            .fontColor(TextToken.primary)
          Text(`当前 v${this.currentVersion}  →  最新 v${this.release.version}${this.release.publishedAt.length > 0 ? ' · ' + this.release.publishedAt : ''}`)
            .fontSize(Font.caption)
            .fontColor(TextToken.secondary)
        }.width('100%').alignItems(HorizontalAlign.Start)

        Scroll() {
          Text(this.release.notes.length > 0 ? this.release.notes : '包含性能优化与问题修复。')
            .fontSize(Font.label)
            .lineHeight(Font.labelLine)
            .fontColor(TextToken.primary)
            .width('100%')
            .textAlign(TextAlign.Start)
        }
        .width('100%')
        .constraintSize({ minHeight: 80, maxHeight: 200 })
        .padding(Space.s3)
        .backgroundColor(Bg.card)
        .border({ width: 1, color: Semantic.borderSubtle, radius: Radius.md })
        .borderRadius(Radius.md)

        Row({ space: Space.s2 }) {
          Button('忽略此版本')
            .fontSize(Font.caption)
            .fontColor(TextToken.tertiary)
            .backgroundColor(Color.Transparent)
            .height(Size.buttonMd)
            .onClick(() => this.onIgnore())
          Blank()
          Button('复制链接')
            .fontSize(Font.caption + 1)
            .fontColor(TextToken.primary)
            .backgroundColor('rgba(255,255,255,0.08)')
            .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
            .borderRadius(Radius.full)
            .height(38)
            .padding({ left: Space.s4, right: Space.s4 })
            .onClick(() => this.onCopyLink())
        Button('前往下载')
          .fontSize(Font.caption + 1)
          .fontWeight(FontWeight.Bold)
          .fontColor('#05070B')
          .backgroundColor('#F8FAFC')
          .borderRadius(Radius.full)
          .height(38)
          .padding({ left: Space.s5, right: Space.s5 })
          .onClick(() => this.onDownload())
        }.width('100%').padding({ top: Space.s1 })
      }
      .width('86%')
      .constraintSize({ maxWidth: 440 })
      .padding(Space.s5)
      .linearGradient({
        angle: 160,
        colors: [['rgba(26,32,46,0.94)', 0.0], ['rgba(11,14,22,0.96)', 1.0]]
      })
      .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
      .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: 26 })
      .borderRadius(26)
      .shadow({ radius: 56, color: 'rgba(0,0,0,0.72)', offsetX: 0, offsetY: 18 })
    }
    .width('100%')
    .height('100%')
    .zIndex(Z.modal)
  }
}
