/*
 * GameCard.ets - Obsidian Console Glass cover tile for the library grid.
 *
 * Fixes sandbox Image() loading via fileUri.getUriFromPath() + onError fallback,
 * upgrades fallback covers with layered gradients + Switch 1/2 platform accent bars,
 * anchors S1/S2 & FPS pills cleanly in top corners without hardcoded pixel offsets,
 * and allows 2-line titles so similar franchise entries stay distinguishable.
 */

import { Bg, Surface, Text as TextToken, Semantic, Platform, CoverPalette, Space, Font, Radius, Motion, Size } from '../theme/Tokens';
import { isSwitch2, imageUriFor } from '../pages/GameLibrary';
import { BadgeSpec, BadgeFit, fitBadges } from './GameBadges';
import dmhost from 'libdmhost.so';

/** What the card is doing right now. */
export enum CardState {
  /** At rest. */
  Idle,
  /** The gamepad or keyboard pointer is here. */
  Focus,
  /** A finger is down. */
  Press,
  /** The data is incomplete: RomFS or the patched modules are missing. */
  Incomplete,
  /** startGame has been called and the first frame has not arrived yet. */
  Launching,
  /** A data check is running. */
  Verifying
}

@Component
export struct GameCard {
  /** The display name. */
  @Prop name: string = '';
  /** The title ID: the placeholder colour, S1/S2 badge and watermark come from it. */
  @Prop titleId: string = '';
  /** A human size such as "14.7 GB". */
  @Prop sizeLabel: string = '';
  /** The cover image's absolute path, or '' for the placeholder. */
  @Prop iconPath: string = '';
  /** The cover's edge length; the portrait list passes a smaller value. */
  @Prop coverSize: number = Size.cardCoverLandscape;
  /** The current state. */
  @Prop state: CardState = CardState.Idle;
  /** The game's facts, most telling first (S5, GameBadges.badgesFor). */
  @Prop badges: BadgeSpec[] = [];
  /** How many badges the cover has room for; the rest become a "+N". */
  @Prop badgeSlots: number = 2;
  /** A running job's fraction, 0..1, drawn as a bar along the bottom of the artwork; -1 for no bar. */
  @Prop progress: number = -1;
  /** The measured frame rate as a short label ("60 fps"), or '' when the game was never measured. */
  @Prop perfLabel: string = '';
  /** 'good' | 'fair' | 'poor' | 'none' — the badge's colour, from GamePerf.perfGrade. */
  @Prop perfGrade: string = 'none';
  /** Called when the card is activated (tap, or the gamepad's A). */
  onActivate: () => void = () => {};
  /** Called on a long press (500 ms) or the gamepad's menu key. */
  onDetails: () => void = () => {};

  @State private imgFailed: boolean = false;
  @State private pressed: boolean = false;

  /** Layered geometric art placeholder for packs without icon.jpg (or failed image decode). */
  @Builder
  placeholderCover() {
    Stack({ alignContent: Alignment.BottomEnd }) {
      Column()
        .width('100%')
        .height('100%')
        .linearGradient({
          angle: 145,
          colors: [
            [CoverPalette.lighten(CoverPalette.forTitle(this.titleId), 0.10), 0.0],
            [CoverPalette.forTitle(this.titleId), 0.45],
            [CoverPalette.darken(CoverPalette.forTitle(this.titleId), 0.38), 1.0]
          ]
        })

      // Top-left subtle specular sheen
      Column()
        .width('100%')
        .height('100%')
        .radialGradient({
          center: ['18%', '14%'],
          radius: '75%',
          colors: [['rgba(255,255,255,0.16)', 0.0], ['rgba(255,255,255,0.0)', 1.0]]
        })

      // Monogram texture
      Text(CoverPalette.initialOf(this.name))
        .fontSize(Math.round(this.coverSize * 0.56))
        .fontWeight(FontWeight.Bold)
        .fontColor('rgba(255,255,255,0.14)')
        .lineHeight(Math.round(this.coverSize * 0.56) * 1.05)
        .margin({ right: this.coverSize * 0.04, bottom: -this.coverSize * 0.06 })

      // Bottom subtle scrim + micro titleId stamp
      Row() {
        Column()
          .width(3)
          .height(12)
          .borderRadius(Radius.full)
          .backgroundColor(isSwitch2(this.titleId) ? Semantic.coral : Semantic.accent)
          .margin({ right: 6 })
        Text(this.titleId.substring(0, 8))
          .fontSize(Font.micro)
          .fontColor('rgba(241,245,249,0.58)')
          .letterSpacing(0.8)
      }
      .width('100%')
      .padding({ left: 10, right: 10, bottom: 8, top: 14 })
      .alignItems(VerticalAlign.Center)
      .linearGradient({
        angle: 180,
        colors: [['rgba(8,12,20,0.0)', 0.0], ['rgba(8,12,20,0.68)', 1.0]]
      })
    }
    .width('100%')
    .height('100%')
  }

  /** Real cover artwork using HarmonyOS fileUri with automatic fallback on error. */
  @Builder
  realCover() {
    Image(imageUriFor(this.iconPath))
      .width('100%')
      .height('100%')
      .objectFit(ImageFit.Cover)
      .interpolation(ImageInterpolation.High)
      .onError(() => {
        this.imgFailed = true;
      })
  }

  /** Launching overlay while guest initializes (3-8 s). */
  @Builder
  launchingOverlay() {
    Column({ space: Space.s2 }) {
      LoadingProgress()
        .width(30)
        .height(30)
        .color(Semantic.accent)
      Text('正在启动')
        .fontSize(Font.caption)
        .fontWeight(FontWeight.Medium)
        .fontColor(TextToken.primary)
    }
    .width('100%')
    .height('100%')
    .justifyContent(FlexAlign.Center)
    .backgroundColor(Bg.overlay)
  }

  /** Verifying overlay. */
  @Builder
  verifyingOverlay() {
    Column({ space: Space.s2 }) {
      LoadingProgress()
        .width(24)
        .height(24)
        .color(Semantic.warning)
      Text('正在校验')
        .fontSize(Font.caption)
        .fontColor(TextToken.primary)
    }
    .width('100%')
    .height('100%')
    .justifyContent(FlexAlign.Center)
    .backgroundColor(Bg.overlay)
  }

  /** Non-redundant status badges (skip '可运行' on cover since subtitle already states it). */
  private coverBadges(): BadgeFit {
    const filtered: BadgeSpec[] = this.badges.filter((b: BadgeSpec): boolean => b.text !== '可运行');
    return fitBadges(filtered, Math.max(1, this.badgeSlots - 1));
  }

  private perfColor(): string {
    if (this.perfGrade === 'good') return Semantic.success;
    if (this.perfGrade === 'fair') return Semantic.warning;
    if (this.perfGrade === 'poor') return Semantic.danger;
    return TextToken.tertiary;
  }

  build() {
    Column({ space: 6 }) {
      Stack({ alignContent: Alignment.TopStart }) {
        if (this.iconPath.length > 0 && !this.imgFailed) {
          this.realCover()
        } else {
          this.placeholderCover()
        }

        // Top subtle vignette so corner pills always read crisply on bright covers
        Column()
          .width('100%')
          .height(36)
          .linearGradient({
            angle: 180,
            colors: [['rgba(8,12,20,0.58)', 0.0], ['rgba(8,12,20,0.0)', 1.0]]
          })

        if (this.state === CardState.Launching) {
          this.launchingOverlay()
        } else if (this.state === CardState.Verifying) {
          this.verifyingOverlay()
        }

        // Top-left: Switch 1 / Switch 2 platform pill + critical status badge
        Row({ space: 4 }) {
          Text(isSwitch2(this.titleId) ? 'S2' : 'S1')
            .fontSize(Font.micro)
            .fontWeight(FontWeight.Bold)
            .fontColor(isSwitch2(this.titleId) ? Platform.s2Text : Platform.s1Text)
            .padding({ left: 6, right: 6, top: 2, bottom: 2 })
            .backgroundColor(isSwitch2(this.titleId) ? Platform.s2Bg : Platform.s1Bg)
            .border({
              width: 1,
              color: isSwitch2(this.titleId) ? Platform.s2Border : Platform.s1Border,
              radius: Radius.sm
            })
            .borderRadius(Radius.sm)

          ForEach(this.coverBadges().shown, (b: BadgeSpec) => {
            Text(b.text)
              .fontSize(Font.micro)
              .fontWeight(FontWeight.Medium)
              .fontColor(b.color)
              .padding({ left: 6, right: 6, top: 2, bottom: 2 })
              .backgroundColor(Surface.pillBg)
              .border({ width: 1, color: Semantic.borderSubtle, radius: Radius.sm })
              .borderRadius(Radius.sm)
          }, (b: BadgeSpec) => b.text)

          if (this.coverBadges().overflow > 0) {
            Text('+' + this.coverBadges().overflow)
              .fontSize(Font.micro)
              .fontColor(TextToken.secondary)
              .padding({ left: 5, right: 5, top: 2, bottom: 2 })
              .backgroundColor(Surface.pillBg)
              .borderRadius(Radius.sm)
          }
        }
        .margin({ left: 6, top: 6 })

        // Top-right: measured FPS pill (properly corner-aligned, zero hardcoded coverSize math)
        if (this.perfLabel.length > 0) {
          Row({ space: 4 }) {
            Circle({ width: 5, height: 5 })
              .fill(this.perfColor())
            Text(this.perfLabel)
              .fontSize(Font.micro)
              .fontWeight(FontWeight.Bold)
              .fontColor(this.perfColor())
          }
          .padding({ left: 6, right: 6, top: 2, bottom: 2 })
          .backgroundColor(Surface.pillBg)
          .border({ width: 1, color: Semantic.borderSubtle, radius: Radius.sm })
          .borderRadius(Radius.sm)
          .alignSelf(ItemAlign.End)
          .position({ right: 6, top: 6 })
        }

        // Bottom edge: running job progress bar
        if (this.progress >= 0 && this.progress < 1) {
          Row() {
            Column()
              .width(`${Math.max(2, Math.round(this.progress * 100))}%`)
              .height(3)
              .backgroundColor(Semantic.accent)
          }
          .width('100%')
          .height(3)
          .backgroundColor('rgba(0,0,0,0.48)')
          .position({ left: 0, bottom: 0 })
        }
      }
      .width(this.coverSize)
      .height(this.coverSize)
      .flexShrink(0)
      .borderRadius(Radius.cover)
      .clip(true)
      .border({
        width: this.state === CardState.Focus || this.state === CardState.Verifying ? Size.focusRing : 1,
        color: this.state === CardState.Verifying ? Semantic.warning
          : (this.state === CardState.Focus
            ? (isSwitch2(this.titleId) ? Platform.s2Text : TextToken.primary)
            : Surface.hairlineTop),
        radius: Radius.cover
      })
      .shadow(this.state === CardState.Focus
        ? { radius: 26, color: CoverPalette.rgba(CoverPalette.forTitle(this.titleId), 0.52), offsetX: 0, offsetY: 8 }
        : { radius: 12, color: 'rgba(0,0,0,0.38)', offsetX: 0, offsetY: 4 })
      .opacity(this.state === CardState.Incomplete ? 0.45 : 1)

      // Caption block: 2-line title + concise size/status line (preserves 'GB · 可运行' for nxctl)
      Column({ space: 2 }) {
        Text(this.name.length > 0 ? this.name : this.titleId)
          .fontSize(Font.label)
          .fontWeight(this.state === CardState.Focus ? FontWeight.Bold : FontWeight.Medium)
          .fontColor(this.state === CardState.Incomplete ? TextToken.tertiary : TextToken.primary)
          .lineHeight(18)
          .maxLines(2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .width(this.coverSize)
          .textAlign(TextAlign.Center)
        Text(this.state === CardState.Incomplete
          ? `${this.sizeLabel} · 数据不完整`
          : `${this.sizeLabel} · 可运行`)
          .fontSize(Font.caption)
          .fontColor(TextToken.secondary)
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
      x: this.pressed ? Motion.scalePress : (this.state === CardState.Focus ? Motion.scaleFocus : 1),
      y: this.pressed ? Motion.scalePress : (this.state === CardState.Focus ? Motion.scaleFocus : 1)
    })
    .animation({ duration: Motion.duration(Motion.base), curve: Motion.curve })
    .onTouch((e: TouchEvent) => {
      if (e.type === TouchType.Down) this.pressed = true;
      else if (e.type === TouchType.Up || e.type === TouchType.Cancel) this.pressed = false;
    })
    .onClick(() => {
      if (this.state === CardState.Launching) return;
      this.onActivate();
    })
    .parallelGesture(
      LongPressGesture({ repeat: false, duration: 500 })
        .onAction(() => {
          dmhost.log(`card: long press on ${this.titleId}`);
        })
        .onActionEnd(() => {
          if (this.state === CardState.Launching) return;
          this.onDetails();
        })
    )
    .accessibilityText(`${this.name}，${this.sizeLabel}，${this.state === CardState.Incomplete ? '数据不完整' : '可运行'}`)
    .accessibilityRole(AccessibilityRoleType.BUTTON)
  }
}
