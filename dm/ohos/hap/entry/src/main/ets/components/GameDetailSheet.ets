/*
 * GameDetailSheet.ets - Obsidian Console Glass split-pane detail sheet (Phase 2).
 *
 * Landscape renders a 2-column frosted modal (Left: real cover art + platform pill + pinned
 * "启动游戏" CTA + 2x2 quick actions; Right: scrollable KPI performance telemetry tiles +
 * build lock card + compact metadata). Portrait stacks cleanly into a single scrollable sheet.
 */

import { Bg, Surface, Control, Text as TextToken, Semantic, Platform, CoverPalette, Space, Font, Radius, Z, Size } from '../theme/Tokens';
import { GameEntry, humanSize, displayName, isSwitch2, imageUriFor } from '../pages/GameLibrary';
import { PerfRecord, ms, pct, sceneLabel } from '../pages/GamePerf';

interface Fact {
  label: string;
  value: string;
}

@Component
export struct GameDetailSheet {
  @Prop visible: boolean = false;
  @Prop game: GameEntry | null = null;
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
  @State private showAdvanced: boolean = false;

  private facts(): Fact[] {
    const g: GameEntry | null = this.game;
    if (g === null) return [];
    const out: Fact[] = [];
    out.push({ label: '平台', value: isSwitch2(g.titleId) ? 'Switch 2 (Ounce)' : 'Switch 1' });
    out.push({ label: '大小', value: humanSize(g.sizeBytes) });
    if (this.version.length > 0) out.push({ label: '版本', value: this.version });
    out.push({ label: '状态', value: g.hasData ? '可运行' : '数据不完整' });
    return out;
  }

  private advancedFacts(): Fact[] {
    const g: GameEntry | null = this.game;
    if (g === null) return [];
    const out: Fact[] = [];
    out.push({ label: 'Title ID', value: g.titleId });
    out.push({ label: '数据包', value: g.stamp.length > 0 ? g.stamp.substring(0, 12) : '未知' });
    const p: PerfRecord | null = g.perf;
    if (p !== null) {
      out.push({ label: '测量场景', value: sceneLabel(p) });
      if (p.capturedAt.length > 0) {
        out.push({ label: '测量时间', value: p.capturedAt.replace('T', ' ').substring(0, 16) });
      }
    }
    return out;
  }

  private fpsTone(fps: number): string {
    if (fps >= 55) return Semantic.success;
    if (fps >= 30) return Semantic.warning;
    return Semantic.danger;
  }

  @Builder
  coverArt(g: GameEntry) {
    Stack({ alignContent: Alignment.BottomEnd }) {
      if (g.iconPath.length > 0 && !this.coverFailed) {
        Image(imageUriFor(g.iconPath))
          .width('100%')
          .height('100%')
          .objectFit(ImageFit.Cover)
          .interpolation(ImageInterpolation.High)
          .onError(() => { this.coverFailed = true; })
      } else {
        Column()
          .width('100%')
          .height('100%')
          .linearGradient({
            angle: 145,
            colors: [
              [CoverPalette.lighten(CoverPalette.forTitle(g.titleId), 0.10), 0.0],
              [CoverPalette.forTitle(g.titleId), 0.5],
              [CoverPalette.darken(CoverPalette.forTitle(g.titleId), 0.42), 1.0]
            ]
          })
        Text(CoverPalette.initialOf(displayName(g)))
          .fontSize(34)
          .fontWeight(FontWeight.Bold)
          .fontColor('rgba(255,255,255,0.18)')
          .lineHeight(36)
          .margin({ right: 4, bottom: -2 })
      }
    }
    .width(76)
    .height(76)
    .borderRadius(Radius.md)
    .clip(true)
    .border({ width: 1, color: Surface.hairlineTop, radius: Radius.md })
  }

  @Builder
  leftIdentityAndActions(g: GameEntry) {
    Column({ space: Space.s3 }) {
      Row({ space: Space.s3 }) {
        this.coverArt(g)
        Column({ space: 4 }) {
          Row({ space: 6 }) {
            Text(isSwitch2(g.titleId) ? 'Switch 2' : 'Switch 1')
              .fontSize(Font.micro)
              .fontWeight(FontWeight.Bold)
              .fontColor(isSwitch2(g.titleId) ? Platform.s2Text : Platform.s1Text)
              .padding({ left: 7, right: 7, top: 2, bottom: 2 })
              .backgroundColor(isSwitch2(g.titleId) ? Platform.s2Bg : Platform.s1Bg)
              .border({
                width: 1,
                color: isSwitch2(g.titleId) ? Platform.s2Border : Platform.s1Border,
                radius: Radius.sm
              })
              .borderRadius(Radius.sm)
            if (g.kept) {
              Text('已锁定')
                .fontSize(Font.micro)
                .fontColor(Semantic.warning)
                .padding({ left: 6, right: 6, top: 2, bottom: 2 })
                .backgroundColor(Semantic.warningSoft)
                .borderRadius(Radius.sm)
            }
          }
          Text(displayName(g))
            .fontSize(Font.title)
            .fontWeight(FontWeight.Bold)
            .fontColor(TextToken.primary)
            .maxLines(2)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .width('100%')
            .textAlign(TextAlign.Start)
          Text(g.titleId)
            .fontSize(Font.micro)
            .fontColor(TextToken.tertiary)
            .letterSpacing(0.6)
            .width('100%')
            .textAlign(TextAlign.Start)
        }
        .layoutWeight(1)
        .alignItems(HorizontalAlign.Start)
      }
      .width('100%')

      // Primary Launch CTA — always visible without scrolling
      Button('启动游戏')
        .fontSize(Font.body)
        .fontWeight(FontWeight.Bold)
        .fontColor(TextToken.inverse)
        .backgroundColor(Semantic.accent)
        .borderRadius(Radius.md)
        .height(Size.buttonLg)
        .width('100%')
        .shadow(g.hasData ? { radius: 16, color: Semantic.accentGlow, offsetX: 0, offsetY: 4 } : { radius: 0, color: 'rgba(0,0,0,0)', offsetX: 0, offsetY: 0 })
        .enabled(g.hasData && !this.verifying)
        .opacity(g.hasData ? 1 : 0.4)
        .onClick(() => this.onLaunch())

      // 2x2 Quick Actions
      Row({ space: Space.s2 }) {
        Button('导出存档')
          .fontSize(Font.caption)
          .fontColor(TextToken.primary)
          .backgroundColor(Bg.card)
          .border({ width: 1, color: Surface.hairlineTop, radius: Radius.md })
          .borderRadius(Radius.md)
          .height(36)
          .layoutWeight(1)
          .enabled(!this.saveBusy && !this.verifying)
          .onClick(() => this.onExportSave())
        Button('导入存档')
          .fontSize(Font.caption)
          .fontColor(TextToken.primary)
          .backgroundColor(Bg.card)
          .border({ width: 1, color: Surface.hairlineTop, radius: Radius.md })
          .borderRadius(Radius.md)
          .height(36)
          .layoutWeight(1)
          .enabled(!this.saveBusy && !this.verifying)
          .onClick(() => this.onImportSave())
      }
      .width('100%')

      Row({ space: Space.s2 }) {
        Button(this.verifying ? '校验中…' : '校验数据')
          .fontSize(Font.caption)
          .fontColor(TextToken.primary)
          .backgroundColor(Bg.card)
          .border({ width: 1, color: Surface.hairlineTop, radius: Radius.md })
          .borderRadius(Radius.md)
          .height(36)
          .layoutWeight(1)
          .enabled(!this.verifying)
          .onClick(() => this.onVerify())
        Button('删除游戏')
          .fontSize(Font.caption)
          .fontColor(Semantic.danger)
          .backgroundColor(Semantic.dangerSoft)
          .border({ width: 1, color: Semantic.danger, radius: Radius.md })
          .borderRadius(Radius.md)
          .height(36)
          .layoutWeight(1)
          .enabled(!this.verifying)
          .onClick(() => this.onDelete())
      }
      .width('100%')

      if (this.saveNote.length > 0) {
        Text(this.saveNote)
          .fontSize(Font.caption)
          .fontColor(Semantic.accentHover)
          .width('100%')
          .textAlign(TextAlign.Start)
      }
      if (this.verifyNote.length > 0) {
        Text(this.verifyNote)
          .fontSize(Font.caption)
          .fontColor(this.verifyOk ? Semantic.success : Semantic.warning)
          .width('100%')
          .textAlign(TextAlign.Start)
      }
    }
    .width('100%')
  }

  @Builder
  rightTelemetryAndFacts(g: GameEntry) {
    Column({ space: Space.s3 }) {
      // KPI Telemetry Tiles (when perf.json exists)
      if (g.perf !== null) {
        Row({ space: Space.s2 }) {
          Column({ space: 2 }) {
            Text('中位帧率')
              .fontSize(Font.micro)
              .fontColor(TextToken.tertiary)
            Text(g.perf.fpsP50 >= 0 ? `${Math.round(g.perf.fpsP50)} fps` : '未测')
              .fontSize(Font.title)
              .fontWeight(FontWeight.Bold)
              .fontColor(g.perf.fpsP50 >= 0 ? this.fpsTone(g.perf.fpsP50) : TextToken.secondary)
          }
          .layoutWeight(1)
          .padding(Space.s3)
          .backgroundColor(Bg.card)
          .borderRadius(Radius.md)
          .border({ width: 1, color: Surface.hairlineSoft })
          .alignItems(HorizontalAlign.Start)

          Column({ space: 2 }) {
            Text('帧时间 P50 / P95')
              .fontSize(Font.micro)
              .fontColor(TextToken.tertiary)
            Text(`${ms(g.perf.frameMsP50)}`)
              .fontSize(Font.label)
              .fontWeight(FontWeight.Bold)
              .fontColor(TextToken.primary)
            Text(`P95 ${ms(g.perf.frameMsP95)}`)
              .fontSize(Font.micro)
              .fontColor(TextToken.secondary)
          }
          .layoutWeight(1)
          .padding(Space.s3)
          .backgroundColor(Bg.card)
          .borderRadius(Radius.md)
          .border({ width: 1, color: Surface.hairlineSoft })
          .alignItems(HorizontalAlign.Start)

          Column({ space: 2 }) {
            Text('掉帧 / GPU')
              .fontSize(Font.micro)
              .fontColor(TextToken.tertiary)
            Text(pct(g.perf.slowPct))
              .fontSize(Font.label)
              .fontWeight(FontWeight.Bold)
              .fontColor(TextToken.primary)
            Text(g.perf.gpuMsP50 >= 0 ? `GPU ${ms(g.perf.gpuMsP50)}` : 'GPU 未测')
              .fontSize(Font.micro)
              .fontColor(TextToken.secondary)
          }
          .layoutWeight(1)
          .padding(Space.s3)
          .backgroundColor(Bg.card)
          .borderRadius(Radius.md)
          .border({ width: 1, color: Surface.hairlineSoft })
          .alignItems(HorizontalAlign.Start)
        }
        .width('100%')
      }

      // Compact Metadata Table (essential facts only)
      Column({ space: 8 }) {
        ForEach(this.facts(), (f: Fact) => {
          Row() {
            Text(f.label)
              .fontSize(Font.caption)
              .fontColor(TextToken.tertiary)
              .width(72)
              .textAlign(TextAlign.Start)
            Text(f.value)
              .fontSize(Font.caption)
              .fontColor(TextToken.primary)
              .layoutWeight(1)
              .textAlign(TextAlign.End)
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
          }
          .width('100%')
        }, (f: Fact) => f.label)
      }
      .width('100%')
      .padding(Space.s3)
      .backgroundColor(Control.cardBg)
      .borderRadius(Radius.md)
      .border({ width: 1, color: Control.cardBorder })

      // Collapsible Advanced / Build Lock Section
      Column({ space: Space.s2 }) {
        Row() {
          Text('高级与构建选项')
            .fontSize(Font.caption)
            .fontWeight(FontWeight.Medium)
            .fontColor(TextToken.secondary)
          Blank()
          Text(this.showAdvanced ? '收起 ▲' : '展开 ▼')
            .fontSize(Font.micro)
            .fontColor(TextToken.tertiary)
        }
        .width('100%')
        .onClick(() => { this.showAdvanced = !this.showAdvanced; })

        if (this.showAdvanced) {
          if (g.hasData) {
            Row({ space: Space.s2 }) {
              Column({ space: 2 }) {
                Text('锁定当前构建')
                  .fontSize(Font.caption)
                  .fontWeight(FontWeight.Medium)
                  .fontColor(TextToken.primary)
                  .width('100%')
                Text(g.kept ? '已锁定：host 更新不覆盖' : '未锁定：更新后可重建')
                  .fontSize(Font.micro)
                  .fontColor(TextToken.tertiary)
                  .width('100%')
              }
              .layoutWeight(1)
              .alignItems(HorizontalAlign.Start)

              Toggle({ type: ToggleType.Switch, isOn: g.kept })
                .selectedColor(Semantic.warning)
                .onChange((on: boolean) => this.onKeptChange(on))
            }
            .width('100%')
            .padding({ top: 6 })
            .border({ width: { top: 1 }, color: Surface.hairlineSoft })

            if (g.stale && !g.kept) {
              Row({ space: Space.s2 }) {
                Text('构建早于当前 host')
                  .fontSize(Font.micro)
                  .fontColor(Semantic.warning)
                  .layoutWeight(1)
                Button('重新构建')
                  .fontSize(Font.micro)
                  .fontColor(Semantic.accent)
                  .backgroundColor(Semantic.accentSoft)
                  .borderRadius(Radius.full)
                  .height(26)
                  .padding({ left: 10, right: 10 })
                  .onClick(() => this.onRebuild())
              }
              .width('100%')
            }
          }

          ForEach(this.advancedFacts(), (f: Fact) => {
            Row() {
              Text(f.label)
                .fontSize(Font.micro)
                .fontColor(TextToken.tertiary)
                .width(72)
              Text(f.value)
                .fontSize(Font.micro)
                .fontColor(TextToken.secondary)
                .layoutWeight(1)
                .textAlign(TextAlign.End)
                .maxLines(1)
            }
            .width('100%')
          }, (f: Fact) => f.label)
        }
      }
      .width('100%')
      .padding(Space.s3)
      .backgroundColor(Control.cardBgMuted)
      .borderRadius(Radius.md)
      .border({ width: 1, color: Control.cardBorder })

      // Cheats import card (Atmosphère .txt)
      Row({ space: Space.s3 }) {
        Column({ space: 2 }) {
          Text('金手指 (Atmosphère)')
            .fontSize(Font.caption)
            .fontWeight(FontWeight.Medium)
            .fontColor(TextToken.primary)
          Text(this.cheatCount > 0 ? `已导入 ${this.cheatCount} 个 .txt 文件（进游戏后可随时开关）` : '导入 .txt 后进游戏在快捷菜单启用')
            .fontSize(Font.micro)
            .fontColor(this.cheatCount > 0 ? Semantic.success : TextToken.tertiary)
        }
        .layoutWeight(1)
        .alignItems(HorizontalAlign.Start)

        Button(this.cheatCount > 0 ? `导入 (${this.cheatCount})` : '导入 .txt')
          .fontSize(Font.caption)
          .fontColor(Semantic.accent)
          .backgroundColor(Semantic.accentSoft)
          .border({ width: 1, color: Semantic.accent, radius: Radius.sm })
          .borderRadius(Radius.sm)
          .height(30)
          .padding({ left: 10, right: 10 })
          .enabled(!this.saveBusy && !this.verifying)
          .onClick(() => this.onImportCheat())
      }
      .width('100%')
      .padding(Space.s3)
      .backgroundColor(Control.cardBgMuted)
      .borderRadius(Radius.md)
      .border({ width: 1, color: Control.cardBorder })

      Text('存档独立存放，删除游戏数据不会影响存档。')
        .fontSize(Font.micro)
        .fontColor(TextToken.tertiary)
        .width('100%')
        .textAlign(TextAlign.Start)
    }
    .width('100%')
  }

  build() {
    if (this.visible && this.game !== null) {
      Stack({ alignContent: this.landscape ? Alignment.Center : Alignment.Bottom }) {
        // Scrim
        Column()
          .width('100%')
          .height('100%')
          .backgroundColor(Bg.overlay)
          .onClick(() => this.onClose())

        // Modal / Sheet Container
        Column({ space: Space.s3 }) {
          // Header bar with handle + explicit close
          Row() {
            Text('游戏详情')
              .fontSize(Font.label)
              .fontWeight(FontWeight.Bold)
              .fontColor(TextToken.secondary)
            Blank()
            Button('✕')
              .fontSize(Font.label)
              .fontColor(TextToken.secondary)
              .backgroundColor(Bg.card)
              .border({ width: 1, color: Surface.hairlineSoft, radius: Radius.full })
              .borderRadius(Radius.full)
              .width(32)
              .height(32)
              .padding(0)
              .onClick(() => this.onClose())
              .accessibilityText('关闭')
          }
          .width('100%')

          if (this.landscape) {
            Row({ space: Space.s4 }) {
              Scroll() {
                this.leftIdentityAndActions(this.game as GameEntry)
              }
              .width('44%')
              .height('100%')
              .scrollBar(BarState.Off)
              .align(Alignment.TopStart)

              Scroll() {
                this.rightTelemetryAndFacts(this.game as GameEntry)
              }
              .layoutWeight(1)
              .height('100%')
              .scrollBar(BarState.Auto)
              .align(Alignment.TopStart)
            }
            .width('100%')
            .layoutWeight(1)
            .alignItems(VerticalAlign.Top)
          } else {
            Scroll() {
              Column({ space: Space.s4 }) {
                this.leftIdentityAndActions(this.game as GameEntry)
                this.rightTelemetryAndFacts(this.game as GameEntry)
              }
              .width('100%')
            }
            .width('100%')
            .constraintSize({ maxHeight: '78%' })
            .scrollBar(BarState.Auto)
          }
        }
        .width(this.landscape ? '90%' : '100%')
        .constraintSize(this.landscape
          ? { maxWidth: 740, maxHeight: '88%' }
          : { maxHeight: '86%' })
        .height(this.landscape ? '84%' : undefined)
        .padding({ left: Space.s5, right: Space.s5, top: Space.s3, bottom: Space.s4 })
        .backgroundColor(Surface.glassDark)
        .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
        .borderRadius(this.landscape ? Radius.lg : { topLeft: Radius.lg, topRight: Radius.lg })
        .border({ width: 1, color: Surface.hairlineTop, radius: Radius.lg })
        .shadow({ radius: 32, color: 'rgba(0,0,0,0.55)', offsetX: 0, offsetY: 12 })
      }
      .width('100%')
      .height('100%')
      .zIndex(Z.sheet)
    }
  }
}
