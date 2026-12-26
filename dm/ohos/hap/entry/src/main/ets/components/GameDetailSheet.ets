/*
 * GameDetailSheet.ets — Tight two-column Obsidian Console detail card matching nx2ohos_prototype.html (detOverlay).
 *
 * Landscape layout (maxWidth 680, auto-height — zero giant empty box, zero scrolling at rest):
 *   - Left:  176x176 untouched 1:1 squircle icon.jpg (22% radius, colored halo shadow, zero overlays)
 *   - Right: Title + single meta line + crisp 28vp close button
 *            16:9 Cinema Stage (ambient blurred icon.jpg + real measured telemetry overlay, zero redrawn art)
 *            Single horizontal pill row: [▶ 开始游戏] [金手指] [导出存档] [校验] [···]
 *   - Expanding [···] reveals secondary management actions (导入存档, 锁定构建, 重新构建, 删除游戏, 包指纹).
 */

import { Text as TextToken, Semantic, Platform, CoverPalette, Space, Font, Radius, Z } from '../theme/Tokens';
import { GameEntry, humanSize, displayName, isSwitch2, imageUriFor } from '../pages/GameLibrary';
import { PerfRecord, ms, pct, sceneLabel } from '../pages/GamePerf';

@Component
export struct GameDetailSheet {
  @Prop visible: boolean = false;
  @Prop @Watch('onGameChanged') game: GameEntry | null = null;
  @Prop version: string = '';
  @Prop verifyNote: string = '';
  @Prop verifyOk: boolean = true;
  @Prop verifying: boolean = false;
  @Prop landscape: boolean = true;
  onLaunch: () => void = () => {};
  onVerify: () => void = () => {};
  onDelete: () => void = () => {};
  onClose: () => void = () => {};
  onKeptChange: (on: boolean) => void = () => {};
  onRebuild: () => void = () => {};
  onExportSave: () => void = () => {};
  onImportSave: () => void = () => {};
  onImportCheat: () => void = () => {};
  @Prop saveBusy: boolean = false;
  @Prop saveNote: string = '';
  @Prop cheatCount: number = 0;

  @State private coverFailed: boolean = false;
  @State private showMore: boolean = false;
  private lastGameId: string = '';

  private onGameChanged(): void {
    const nextId: string = this.game !== null ? this.game.titleId : '';
    if (nextId !== this.lastGameId) {
      this.coverFailed = false;
      this.showMore = false;
      this.lastGameId = nextId;
    }
  }

  private metaLine(g: GameEntry): string {
    const parts: string[] = [];
    parts.push(isSwitch2(g.titleId) ? 'S2' : 'S1');
    parts.push(humanSize(g.sizeBytes));
    if (this.version.length > 0) parts.push(this.version.startsWith('v') ? this.version : 'v' + this.version);
    parts.push(g.titleId);
    return parts.join(' · ');
  }

  private fpsTone(fps: number): string {
    if (fps >= 55) return Semantic.success;
    if (fps >= 30) return Semantic.warning;
    return '#FDA4AF';
  }

  @Builder
  heroIcon(g: GameEntry, sizeVp: number) {
    Stack({ alignContent: Alignment.Center }) {
      if (g.iconPath.length > 0 && !this.coverFailed) {
        Image(imageUriFor(g.iconPath))
          .width('100%')
          .height('100%')
          .objectFit(ImageFit.Cover)
          .interpolation(ImageInterpolation.High)
          .onError(() => { this.coverFailed = true; })
      } else {
        Column() {
          Circle({ width: 10, height: 10 })
            .fill(CoverPalette.forTitle(g.titleId))
            .shadow({ radius: 14, color: CoverPalette.forTitle(g.titleId), offsetX: 0, offsetY: 0 })
          Blank()
          Text(displayName(g))
            .fontSize(sizeVp >= 140 ? Font.label : Font.caption)
            .fontWeight(FontWeight.Medium)
            .fontColor(TextToken.primary)
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Text(isSwitch2(g.titleId) ? 'S2' : 'S1')
            .fontSize(Font.micro)
            .fontColor('rgba(203,213,225,0.48)')
            .margin({ top: 3 })
        }
        .width('100%')
        .height('100%')
        .padding(sizeVp >= 140 ? 18 : 12)
        .alignItems(HorizontalAlign.Start)
        .linearGradient({
          angle: 155,
          colors: [
            [CoverPalette.rgba(CoverPalette.forTitle(g.titleId), 0.36), 0.0],
            ['rgba(16,21,32,0.96)', 0.62],
            ['rgba(8,10,16,0.98)', 1.0]
          ]
        })
      }
    }
    .width(sizeVp)
    .height(sizeVp)
    .borderRadius(Math.round(sizeVp * 0.22))
    .clip(true)
    .border({ width: 1, color: 'rgba(255,255,255,0.16)', radius: Math.round(sizeVp * 0.22) })
    .shadow({
      radius: 36,
      color: CoverPalette.rgba(CoverPalette.forTitle(g.titleId), 0.42),
      offsetX: 0,
      offsetY: 14
    })
    .flexShrink(0)
  }

  /**
   * 16:9 Cinema Stage — matches prototype's .detail-shot slot without inventing fake artwork:
   * blurs the untouched parsed icon.jpg as living ambient wallpaper and presents real telemetry calmly.
   */
  @Builder
  cinemaStage(g: GameEntry) {
    Stack({ alignContent: Alignment.Center }) {
      // Ambient blurred wallpaper derived verbatim from the game's own icon.jpg
      if (g.iconPath.length > 0 && !this.coverFailed) {
        Image(imageUriFor(g.iconPath))
          .width('100%')
          .height('100%')
          .objectFit(ImageFit.Cover)
          .blur(36)
          .opacity(0.42)
          .scale({ x: 1.24, y: 1.24 })
      }

      // Soft hue gradient & dark cinema scrim
      Column()
        .width('100%')
        .height('100%')
        .linearGradient({
          angle: 135,
          colors: [
            [CoverPalette.rgba(CoverPalette.forTitle(g.titleId), 0.28), 0.0],
            ['rgba(8,11,18,0.62)', 0.55],
            ['rgba(5,7,11,0.82)', 1.0]
          ]
        })

      // Crisp centered telemetry readout (real data only — zero fake numbers)
      if (g.perf !== null) {
        Column({ space: 6 }) {
          Row({ space: 8 }) {
            Text(g.perf.fpsP50 >= 0 ? `${Math.round(g.perf.fpsP50)}` : '—')
              .fontSize(38)
              .fontWeight(FontWeight.Bold)
              .fontColor('#FFFFFF')
              .lineHeight(40)
            Column({ space: 1 }) {
              Text('FPS')
                .fontSize(Font.micro)
                .fontWeight(FontWeight.Bold)
                .fontColor(g.perf.fpsP50 >= 0 ? this.fpsTone(g.perf.fpsP50) : TextToken.tertiary)
                .letterSpacing(1.0)
              Text(g.perf.fpsP50 >= 55 ? '流畅运行' : (g.perf.fpsP50 >= 30 ? '稳定可玩' : '实测中位'))
                .fontSize(Font.micro)
                .fontColor('rgba(235,241,250,0.72)')
            }
            .alignItems(HorizontalAlign.Start)
          }
          .alignItems(VerticalAlign.Center)

          Row({ space: 12 }) {
            Text(`P50 ${ms(g.perf.frameMsP50)}`)
              .fontSize(Font.micro)
              .fontColor('rgba(235,241,250,0.78)')
            Text('·')
              .fontSize(Font.micro)
              .fontColor('rgba(255,255,255,0.28)')
            Text(`P95 ${ms(g.perf.frameMsP95)}`)
              .fontSize(Font.micro)
              .fontColor('rgba(235,241,250,0.78)')
            Text('·')
              .fontSize(Font.micro)
              .fontColor('rgba(255,255,255,0.28)')
            Text(`掉帧 ${pct(g.perf.slowPct)}`)
              .fontSize(Font.micro)
              .fontColor('rgba(235,241,250,0.78)')
            if (g.perf.gpuMsP50 >= 0) {
              Text('·')
                .fontSize(Font.micro)
                .fontColor('rgba(255,255,255,0.28)')
              Text(`GPU ${ms(g.perf.gpuMsP50)}`)
                .fontSize(Font.micro)
                .fontColor('rgba(235,241,250,0.78)')
            }
          }
        }
        .alignItems(HorizontalAlign.Center)
      } else {
        Column({ space: 5 }) {
          Text(g.hasData ? 'ARM64 原生就绪' : '数据不完整')
            .fontSize(Font.body + 1)
            .fontWeight(FontWeight.Bold)
            .fontColor(g.hasData ? '#FFFFFF' : Semantic.warning)
          Text(g.hasData ? '尚未采集帧率样本 · 启动后可在右上角查看实时帧率' : '请重新导入完整的 .nxpk 游戏包')
            .fontSize(Font.micro)
            .fontColor('rgba(235,241,250,0.64)')
        }
        .alignItems(HorizontalAlign.Center)
        .padding({ left: Space.s4, right: Space.s4 })
      }

      // Quiet bottom status & scene caption bar
      Row() {
        Row({ space: 5 }) {
          Circle({ width: 6, height: 6 })
            .fill(g.hasData ? Semantic.success : Semantic.warning)
          Text(g.hasData ? '可运行' : '待修复')
            .fontSize(10)
            .fontColor('rgba(255,255,255,0.82)')
        }
        .alignItems(VerticalAlign.Center)

        if (this.game !== null && this.game.kept) {
          Text('已锁定')
            .fontSize(10)
            .fontColor('#FCD34D')
            .padding({ left: 6, right: 6, top: 1, bottom: 1 })
            .backgroundColor('rgba(245,158,11,0.18)')
            .borderRadius(Radius.full)
            .margin({ left: 8 })
        }

        Blank()

        if (g.perf !== null) {
          Text(`${sceneLabel(g.perf)}${g.perf.capturedAt.length > 0 ? ' · ' + g.perf.capturedAt.replace('T', ' ').substring(0, 10) : ''}`)
            .fontSize(10)
            .fontColor('rgba(255,255,255,0.48)')
        } else {
          Text(isSwitch2(g.titleId) ? 'Switch 2 (Ounce)' : 'Switch 1')
            .fontSize(10)
            .fontColor(isSwitch2(g.titleId) ? Platform.s2Text : 'rgba(255,255,255,0.48)')
        }
      }
      .width('100%')
      .padding({ left: 14, right: 14, bottom: 10 })
      .align(Alignment.Bottom)
      .position({ bottom: 0, left: 0 })
    }
    .width('100%')
    .height(this.landscape ? 142 : 180)
    .borderRadius(14)
    .clip(true)
    .border({ width: 1, color: 'rgba(255,255,255,0.10)', radius: 14 })
  }

  @Builder
  moreDrawer(g: GameEntry) {
    Column({ space: Space.s2 }) {
      Divider().color('rgba(255,255,255,0.08)')

      Row({ space: 8 }) {
        Button('导入存档')
          .fontSize(Font.caption)
          .fontColor(TextToken.primary)
          .backgroundColor('rgba(255,255,255,0.07)')
          .border({ width: 1, color: 'rgba(255,255,255,0.13)', radius: Radius.full })
          .borderRadius(Radius.full)
          .height(30)
          .padding({ left: 12, right: 12 })
          .enabled(!this.saveBusy && !this.verifying)
          .onClick(() => this.onImportSave())

        if (g.hasData && g.stale && !g.kept) {
          Button('重新构建')
            .fontSize(Font.caption)
            .fontColor('#FFFFFF')
            .backgroundColor('rgba(255,255,255,0.09)')
            .border({ width: 1, color: 'rgba(255,255,255,0.18)', radius: Radius.full })
            .borderRadius(Radius.full)
            .height(30)
            .padding({ left: 12, right: 12 })
            .onClick(() => this.onRebuild())
        }

        Row({ space: 6 }) {
          Text('锁定构建')
            .fontSize(Font.micro)
            .fontColor(TextToken.secondary)
          Toggle({ type: ToggleType.Switch, isOn: g.kept })
            .selectedColor(Semantic.warning)
            .onChange((on: boolean) => this.onKeptChange(on))
        }
        .padding({ left: 10, right: 6 })
        .height(30)
        .backgroundColor('rgba(255,255,255,0.05)')
        .borderRadius(Radius.full)

        Blank()

        Button('删除游戏')
          .fontSize(Font.caption)
          .fontColor('#FDA4AF')
          .backgroundColor('rgba(244,63,94,0.14)')
          .border({ width: 1, color: 'rgba(251,113,133,0.34)', radius: Radius.full })
          .borderRadius(Radius.full)
          .height(30)
          .padding({ left: 12, right: 12 })
          .enabled(!this.verifying)
          .onClick(() => this.onDelete())
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      Text(`数据包指纹 ${g.stamp.length > 0 ? g.stamp.substring(0, 12) : '未知'} · 存档独立存放，删除数据不影响存档`)
        .fontSize(10)
        .fontColor(TextToken.tertiary)
        .width('100%')
        .textAlign(TextAlign.Start)
    }
    .width('100%')
    .padding({ top: 2 })
  }

  @Builder
  rightContent(g: GameEntry) {
    Column({ space: 10 }) {
      // Top header: title + single meta line + crisp 28vp close button
      Row({ space: 10 }) {
        Column({ space: 4 }) {
          Text(displayName(g))
            .fontSize(21)
            .fontWeight(FontWeight.Bold)
            .fontColor('#FFFFFF')
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .width('100%')
            .textAlign(TextAlign.Start)
          Text(this.metaLine(g))
            .fontSize(11.5)
            .fontColor('rgba(235,241,250,0.62)')
            .maxLines(1)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .width('100%')
            .textAlign(TextAlign.Start)
        }
        .layoutWeight(1)
        .alignItems(HorizontalAlign.Start)

        Button('✕')
          .fontSize(12)
          .fontColor('rgba(255,255,255,0.78)')
          .backgroundColor('rgba(255,255,255,0.07)')
          .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
          .borderRadius(Radius.full)
          .width(28)
          .height(28)
          .padding(0)
          .flexShrink(0)
          .onClick(() => this.onClose())
          .accessibilityText('关闭')
      }
      .width('100%')
      .alignItems(VerticalAlign.Top)

      // 16:9 Cinema Stage
      this.cinemaStage(g)

      // Feedback lines (shown only when an action reports status)
      if (this.saveNote.length > 0 || this.verifyNote.length > 0) {
        Text(this.saveNote.length > 0 ? this.saveNote : this.verifyNote)
          .fontSize(Font.caption)
          .fontColor(this.saveNote.length > 0 ? Semantic.accentHover : (this.verifyOk ? Semantic.success : Semantic.warning))
          .width('100%')
          .textAlign(TextAlign.Start)
          .maxLines(2)
      }

      // Single crisp horizontal action pill row (mirrors prototype verbatim!)
      Row({ space: 8 }) {
        Button() {
          Row({ space: 6 }) {
            Polygon({ width: 8, height: 10 })
              .points([[0.5, 0], [8, 5], [0.5, 10]])
              .fill('#05070B')
            Text('开始游戏')
              .fontSize(12.5)
              .fontWeight(FontWeight.Bold)
              .fontColor('#05070B')
          }
          .alignItems(VerticalAlign.Center)
        }
        .backgroundColor('#F8FAFC')
        .borderRadius(Radius.full)
        .height(36)
        .padding({ left: 18, right: 18 })
        .enabled(g.hasData && !this.verifying)
        .opacity(g.hasData ? 1 : 0.4)
        .shadow(g.hasData ? { radius: 14, color: 'rgba(255,255,255,0.16)', offsetX: 0, offsetY: 3 } : { radius: 0, color: 'rgba(0,0,0,0)', offsetX: 0, offsetY: 0 })
        .onClick(() => this.onLaunch())
        .accessibilityText('开始游戏')
        .accessibilityRole(AccessibilityRoleType.BUTTON)

        Button(this.cheatCount > 0 ? `金手指 (${this.cheatCount})` : '金手指')
          .fontSize(12)
          .fontColor('#FFFFFF')
          .backgroundColor('rgba(255,255,255,0.07)')
          .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
          .borderRadius(Radius.full)
          .height(36)
          .padding({ left: 13, right: 13 })
          .enabled(!this.saveBusy && !this.verifying)
          .onClick(() => this.onImportCheat())

        Button('导出存档')
          .fontSize(12)
          .fontColor('#FFFFFF')
          .backgroundColor('rgba(255,255,255,0.07)')
          .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
          .borderRadius(Radius.full)
          .height(36)
          .padding({ left: 13, right: 13 })
          .enabled(!this.saveBusy && !this.verifying)
          .onClick(() => this.onExportSave())

        Button(this.verifying ? '校验中' : '校验')
          .fontSize(12)
          .fontColor('#FFFFFF')
          .backgroundColor('rgba(255,255,255,0.07)')
          .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
          .borderRadius(Radius.full)
          .height(36)
          .padding({ left: 13, right: 13 })
          .enabled(!this.verifying)
          .onClick(() => this.onVerify())

        Button() {
          Row({ space: 3.5 }) {
            Circle({ width: 3.5, height: 3.5 })
              .fill(this.showMore ? '#05070B' : 'rgba(255,255,255,0.86)')
            Circle({ width: 3.5, height: 3.5 })
              .fill(this.showMore ? '#05070B' : 'rgba(255,255,255,0.86)')
            Circle({ width: 3.5, height: 3.5 })
              .fill(this.showMore ? '#05070B' : 'rgba(255,255,255,0.86)')
          }
          .alignItems(VerticalAlign.Center)
          .justifyContent(FlexAlign.Center)
        }
        .backgroundColor(this.showMore ? '#F8FAFC' : 'rgba(255,255,255,0.07)')
        .border({ width: 1, color: this.showMore ? '#FFFFFF' : 'rgba(255,255,255,0.14)', radius: Radius.full })
        .borderRadius(Radius.full)
        .width(36)
        .height(36)
        .padding(0)
        .onClick(() => { this.showMore = !this.showMore; })
        .accessibilityText('更多操作')
      }
      .width('100%')
      .alignItems(VerticalAlign.Center)

      if (this.showMore) {
        this.moreDrawer(g)
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
  }

  build() {
    if (this.visible && this.game !== null) {
      Stack({ alignContent: Alignment.Center }) {
        // Frosted dimmed scrim
        Column()
          .width('100%')
          .height('100%')
          .backgroundColor('rgba(4,6,12,0.72)')
          .onClick(() => this.onClose())

        // Tight two-column Obsidian Console Glass card (auto-height, zero dead space!)
        if (this.landscape) {
          Row({ space: 24 }) {
            this.heroIcon(this.game as GameEntry, 184)
            Column() {
              this.rightContent(this.game as GameEntry)
            }
            .layoutWeight(1)
            .alignItems(HorizontalAlign.Start)
          }
          .width('90%')
          .constraintSize({ maxWidth: 680 })
          .padding({ left: 22, right: 22, top: 20, bottom: 18 })
          .alignItems(VerticalAlign.Top)
          .linearGradient({
            angle: 160,
            colors: [['rgba(24,30,44,0.92)', 0.0], ['rgba(11,14,22,0.94)', 1.0]]
          })
          .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
          .borderRadius(26)
          .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: 26 })
          .shadow({ radius: 60, color: 'rgba(0,0,0,0.74)', offsetX: 0, offsetY: 20 })
          .transition(
            TransitionEffect.OPACITY
              .combine(TransitionEffect.scale({ x: 0.95, y: 0.95 }))
              .animation({ duration: 240, curve: Curve.FastOutSlowIn })
          )
        } else {
          Scroll() {
            Column({ space: 18 }) {
              this.heroIcon(this.game as GameEntry, 112)
              this.rightContent(this.game as GameEntry)
            }
            .width('100%')
            .alignItems(HorizontalAlign.Start)
            .padding(22)
          }
          .width('92%')
          .constraintSize({ maxWidth: 460, maxHeight: '88%' })
          .linearGradient({
            angle: 160,
            colors: [['rgba(24,30,44,0.92)', 0.0], ['rgba(11,14,22,0.94)', 1.0]]
          })
          .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
          .borderRadius(26)
          .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: 26 })
          .shadow({ radius: 60, color: 'rgba(0,0,0,0.74)', offsetX: 0, offsetY: 20 })
        }
      }
      .width('100%')
      .height('100%')
      .zIndex(Z.sheet)
    }
  }
}
