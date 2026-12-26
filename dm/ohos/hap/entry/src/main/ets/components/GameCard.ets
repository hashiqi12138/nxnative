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
  @Prop @Watch('onIconChanged') iconPath: string = '';
  /** True in the landscape horizontal focus dock: hides captions on unfocused tiles for calm cinema minimalism. */
  @Prop dockCompact: boolean = false;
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

  private onIconChanged(): void {
    this.imgFailed = false;
  }

  /** Restrained frosted-obsidian placeholder for packs without icon.jpg (no giant monogram box). */
  @Builder
  placeholderCover() {
    Column() {
      Circle({ width: 9, height: 9 })
        .fill(CoverPalette.forTitle(this.titleId))
        .shadow({ radius: 14, color: CoverPalette.forTitle(this.titleId), offsetX: 0, offsetY: 0 })

      Blank()

      Column({ space: 3 }) {
        Text(this.name.length > 0 ? this.name : this.titleId)
          .fontSize(this.dockCompact ? 10 : Math.max(12, Math.round(this.coverSize * 0.095)))
          .fontWeight(FontWeight.Medium)
          .fontColor('rgba(241,245,249,0.90)')
          .maxLines(this.dockCompact ? 1 : 2)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .width('100%')
          .textAlign(TextAlign.Start)
        Text(this.dockCompact
          ? (isSwitch2(this.titleId) ? 'S2' : 'S1')
          : `${isSwitch2(this.titleId) ? 'S2' : 'S1'} · ${this.titleId.substring(0, 8)}`)
          .fontSize(Font.micro)
          .fontColor('rgba(203,213,225,0.44)')
          .letterSpacing(0.4)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .width('100%')
          .textAlign(TextAlign.Start)
      }
      .width('100%')
    }
    .width('100%')
    .height('100%')
    .padding(Math.round(this.coverSize * 0.11))
    .alignItems(HorizontalAlign.Start)
    .linearGradient({
      angle: 155,
      colors: [
        [CoverPalette.rgba(CoverPalette.forTitle(this.titleId), 0.30), 0.0],
        ['rgba(20,25,36,0.95)', 0.55],
        ['rgba(10,13,20,0.98)', 1.0]
      ]
    })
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

  /** Size of the squircle tile itself: focused tile swells gracefully in the horizontal dock (62 -> 76vp). */
  private tileDim(): number {
    if (this.dockCompact && this.state === CardState.Focus) {
      return Math.round(this.coverSize * 1.22);
    }
    return this.coverSize;
  }

  private squircleRadius(): number {
    return Math.round(this.tileDim() * 0.22);
  }

  build() {
    Column({ space: 8 }) {
      // Untouched 1:1 square icon surface: zero stamped pills or dark vignette covering the artwork
      Stack({ alignContent: Alignment.Center }) {
        if (this.iconPath.length > 0 && !this.imgFailed) {
          this.realCover()
        } else {
          this.placeholderCover()
        }

        if (this.state === CardState.Launching) {
          this.launchingOverlay()
        } else if (this.state === CardState.Verifying) {
          this.verifyingOverlay()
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
      .width(this.tileDim())
      .height(this.tileDim())
      .flexShrink(0)
      .borderRadius(this.squircleRadius())
      .clip(true)
      .border({
        width: this.state === CardState.Focus || this.state === CardState.Verifying ? Size.focusRing : 1,
        color: this.state === CardState.Verifying ? Semantic.warning
          : (this.state === CardState.Focus
            ? 'rgba(255,255,255,0.92)'
            : 'rgba(255,255,255,0.12)'),
        radius: this.squircleRadius()
      })
      .shadow(this.state === CardState.Focus
        ? { radius: 26, color: CoverPalette.rgba(CoverPalette.forTitle(this.titleId), 0.62), offsetX: 0, offsetY: 10 }
        : { radius: 12, color: 'rgba(0,0,0,0.42)', offsetX: 0, offsetY: 5 })
      .opacity(this.state === CardState.Incomplete ? 0.45 : (this.state === CardState.Focus ? 1 : (this.dockCompact ? 0.66 : 0.86)))
      .animation({ duration: Motion.duration(260), curve: Motion.curve })

      // Clean typography metadata below the icon (landscape dock shows caption on focused tile only)
      Column({ space: 2 }) {
        Text(this.name.length > 0 ? this.name : this.titleId)
          .fontSize(this.dockCompact ? Font.micro + 1 : Font.caption + 1)
          .fontWeight(this.state === CardState.Focus ? FontWeight.Bold : FontWeight.Medium)
          .fontColor(this.state === CardState.Incomplete ? TextToken.tertiary : TextToken.primary)
          .lineHeight(15)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .width(this.dockCompact ? Math.round(this.coverSize * 1.48) : this.coverSize)
          .textAlign(TextAlign.Center)
        if (!this.dockCompact) {
          Text(this.state === CardState.Incomplete
            ? `${isSwitch2(this.titleId) ? 'S2' : 'S1'} · ${this.sizeLabel} · 数据不完整`
            : `${isSwitch2(this.titleId) ? 'S2' : 'S1'} · ${this.sizeLabel} · 可运行`)
            .fontSize(Font.micro + 1)
            .fontColor(TextToken.secondary)
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .width(this.coverSize)
            .textAlign(TextAlign.Center)
        }
      }
      .width(this.dockCompact ? Math.round(this.coverSize * 1.48) : this.coverSize)
      .alignItems(HorizontalAlign.Center)
      .opacity(this.dockCompact ? (this.state === CardState.Focus ? 1 : 0) : 1)
      .animation({ duration: Motion.duration(220), curve: Motion.curve })
    }
    .width(this.dockCompact ? Math.round(this.coverSize * 1.24) + 10 : this.coverSize)
    .height(this.dockCompact ? Math.round(this.coverSize * 1.22) + 22 : this.coverSize + 48)
    .justifyContent(FlexAlign.End)
    .alignItems(HorizontalAlign.Center)
    .scale({
      x: this.pressed ? Motion.scalePress : 1,
      y: this.pressed ? Motion.scalePress : 1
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
