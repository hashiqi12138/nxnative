/*
 * HeroSpotlight.ets — Borderless cinema Hero Spotlight for the focused game.
 * Dedicated @Component (instead of @Builder value snapshot) so ArkUI ALWAYS
 * reactively updates icon, ambient shadow, title, metadata, and actions on focus changes.
 */

import { Text as TextToken, Platform, CoverPalette, Semantic, Space, Font, Radius, Motion } from '../theme/Tokens';
import { GameEntry, humanSize, displayName, isSwitch2, imageUriFor } from '../pages/GameLibrary';
import { perfBadge, perfGrade } from '../pages/GamePerf';

@Component
export struct HeroSpotlight {
  @Prop @Watch('onGameChanged') game: GameEntry = {
    titleId: '',
    root: '',
    name: '',
    nameZh: '',
    stamp: '',
    sizeBytes: 0,
    hasData: false,
    iconPath: '',
    kept: false,
    stale: false,
    perf: null,
    lastLaunch: 0
  };
  @Prop compact: boolean = false;
  @Prop portrait: boolean = false;
  @Prop launching: boolean = false;

  onLaunch: () => void = () => {};
  onDetail: () => void = () => {};

  @State private imgFailed: boolean = false;

  private onGameChanged(): void {
    this.imgFailed = false;
  }

  private iconDim(): number {
    if (this.portrait) return 164;
    // Exact 2.4x dramatic scale ratio vs 62-64vp landscape dock (matching v3 prototype 228:96)
    return this.compact ? 152 : 196;
  }

  private squircleR(): number {
    return Math.round(this.iconDim() * 0.22);
  }

  @Builder
  heroIconBox() {
    Stack({ alignContent: Alignment.Center }) {
      if (this.game.iconPath.length > 0 && !this.imgFailed) {
        Image(imageUriFor(this.game.iconPath))
          .width('100%')
          .height('100%')
          .objectFit(ImageFit.Cover)
          .interpolation(ImageInterpolation.High)
          .onError(() => { this.imgFailed = true; })
      } else {
        Column() {
          Circle({ width: 10, height: 10 })
            .fill(CoverPalette.forTitle(this.game.titleId))
            .shadow({ radius: 16, color: CoverPalette.forTitle(this.game.titleId), offsetX: 0, offsetY: 0 })
          Blank()
          Column({ space: 3 }) {
            Text(displayName(this.game))
              .fontSize(this.compact ? 13 : 15)
              .fontWeight(FontWeight.Medium)
              .fontColor('rgba(241,245,249,0.90)')
              .maxLines(2)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
              .width('100%')
              .textAlign(TextAlign.Start)
            Text(`${isSwitch2(this.game.titleId) ? 'S2' : 'S1'} · ${this.game.titleId.substring(0, 8)}`)
              .fontSize(Font.micro)
              .fontColor('rgba(203,213,225,0.44)')
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
              .width('100%')
              .textAlign(TextAlign.Start)
          }
          .width('100%')
        }
        .width('100%')
        .height('100%')
        .padding(Math.round(this.iconDim() * 0.12))
        .alignItems(HorizontalAlign.Start)
        .linearGradient({
          angle: 155,
          colors: [
            [CoverPalette.rgba(CoverPalette.forTitle(this.game.titleId), 0.36), 0.0],
            ['rgba(16,21,32,0.96)', 0.58],
            ['rgba(8,10,16,0.98)', 1.0]
          ]
        })
      }
    }
    .width(this.iconDim())
    .height(this.iconDim())
    .flexShrink(0)
    .borderRadius(this.squircleR())
    .clip(true)
    .border({
      width: 1,
      color: 'rgba(255,255,255,0.18)',
      radius: this.squircleR()
    })
    .shadow({
      radius: 44,
      color: CoverPalette.rgba(CoverPalette.forTitle(this.game.titleId), 0.62),
      offsetX: 0,
      offsetY: 16
    })
    .animation({ duration: Motion.duration(360), curve: Motion.curve })
    .onClick(() => this.onDetail())
  }

  @Builder
  heroCopyAndCta() {
    Column({ space: this.portrait ? 8 : 10 }) {
      Row({ space: 8 }) {
        Text(isSwitch2(this.game.titleId) ? 'S2' : 'S1')
          .fontSize(Font.micro)
          .fontWeight(FontWeight.Bold)
          .fontColor(isSwitch2(this.game.titleId) ? Platform.s2Text : Platform.s1Text)
          .padding({ left: 8, right: 8, top: 3, bottom: 3 })
          .backgroundColor(isSwitch2(this.game.titleId) ? Platform.s2Bg : Platform.s1Bg)
          .borderRadius(Radius.full)

        Text(humanSize(this.game.sizeBytes))
          .fontSize(Font.caption)
          .fontColor(TextToken.secondary)

        if (perfBadge(this.game.perf).length > 0) {
          Text(`· ${perfBadge(this.game.perf)}`)
            .fontSize(Font.caption)
            .fontWeight(FontWeight.Medium)
            .fontColor(perfGrade(this.game.perf) === 'good' ? Semantic.success
              : (perfGrade(this.game.perf) === 'fair' ? Semantic.warning : Semantic.danger))
        }

        Row({ space: 4 }) {
          Circle({ width: 6, height: 6 })
            .fill(this.game.hasData ? Semantic.success : Semantic.warning)
          Text(this.game.hasData ? '可运行' : '数据不完整')
            .fontSize(Font.caption)
            .fontColor(this.game.hasData ? TextToken.secondary : Semantic.warning)
        }
        .alignItems(VerticalAlign.Center)
      }
      .justifyContent(this.portrait ? FlexAlign.Center : FlexAlign.Start)

      Text(displayName(this.game))
        .fontSize(this.portrait ? 22 : (this.compact ? 29 : 36))
        .fontWeight(FontWeight.Bold)
        .fontColor('#FFFFFF')
        .maxLines(1)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
        .width('100%')
        .textAlign(this.portrait ? TextAlign.Center : TextAlign.Start)

      Row({ space: Space.s3 }) {
        Button() {
          Row({ space: 8 }) {
            if (this.launching) {
              LoadingProgress()
                .width(14)
                .height(14)
                .color('#05070B')
            } else {
              Polygon({ width: 10, height: 11 })
                .points([[1, 0], [10, 5.5], [1, 11]])
                .fill('#05070B')
            }
            Text(this.launching ? '正在启动…' : '开始游戏')
              .fontSize(Font.label)
              .fontWeight(FontWeight.Bold)
              .fontColor('#05070B')
          }
          .alignItems(VerticalAlign.Center)
        }
        .backgroundColor('#F8FAFC')
        .borderRadius(Radius.full)
        .height(this.compact ? 38 : 42)
        .padding({ left: Space.s6, right: Space.s6 })
        .shadow(this.game.hasData
          ? { radius: 22, color: CoverPalette.rgba(CoverPalette.forTitle(this.game.titleId), 0.36), offsetX: 0, offsetY: 6 }
          : { radius: 0, color: 'rgba(0,0,0,0)', offsetX: 0, offsetY: 0 })
        .enabled(this.game.hasData && !this.launching)
        .opacity(this.game.hasData ? 1 : 0.45)
        .onClick(() => this.onLaunch())
        .accessibilityText('开始游戏')
        .accessibilityRole(AccessibilityRoleType.BUTTON)

        Button('详情')
          .fontSize(Font.label)
          .fontWeight(FontWeight.Medium)
          .fontColor(TextToken.primary)
          .backgroundColor('rgba(255,255,255,0.08)')
          .border({ width: 1, color: 'rgba(255,255,255,0.16)', radius: Radius.full })
          .borderRadius(Radius.full)
          .height(this.compact ? 38 : 42)
          .padding({ left: Space.s5, right: Space.s5 })
          .onClick(() => this.onDetail())
      }
      .alignItems(VerticalAlign.Center)
      .justifyContent(this.portrait ? FlexAlign.Center : FlexAlign.Start)
      .padding({ top: 4 })
    }
    .layoutWeight(this.portrait ? 0 : 1)
    .width(this.portrait ? '100%' : undefined)
    .alignItems(this.portrait ? HorizontalAlign.Center : HorizontalAlign.Start)
  }

  build() {
    if (this.portrait) {
      Column({ space: Space.s4 }) {
        this.heroIconBox()
        this.heroCopyAndCta()
      }
      .width('100%')
      .padding({ left: Space.s5, right: Space.s5, top: Space.s4, bottom: Space.s3 })
      .alignItems(HorizontalAlign.Center)
    } else {
      Row({ space: 44 }) {
        this.heroIconBox()
        this.heroCopyAndCta()
      }
      .width('100%')
      .padding({ left: 52, right: 52, top: 6, bottom: 6 })
      .alignItems(VerticalAlign.Center)
    }
  }
}
