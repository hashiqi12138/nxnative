/*
 * GalleryPage.ets - Player Media Gallery ("精彩瞬间") + Design System Showcase (Phase 2).
 *
 * Scans <filesDir>/games/<titleId>/reports/<ts>/frames/*.{jpg,jpeg,png} and
 * <filesDir>/screenshots/ asynchronously with watchdog-safe yielding (setTimeout(..., 1)),
 * renders a curated 16:9 media showcase with game filter chips + full-screen Lightbox +
 * DocumentViewPicker export, and retains the S1 Design Token Proof view via a toggle.
 */

import { fileIo as fs, picker } from '@kit.CoreFileKit';
import { router } from '@kit.ArkUI';
import { Bg, Surface, Text as TextToken, Semantic, Platform, CoverPalette, Space, Font, Radius, Motion, Size, Z } from '../theme/Tokens';
import { GameEntry, gamesDir, listGameNames, displayName, isSwitch2, imageUriFor } from './GameLibrary';

interface MediaItem {
  id: string;
  titleId: string;
  gameName: string;
  filePath: string;
  uri: string;
  label: string;
  mtime: number;
}

interface Swatch {
  name: string;
  value: string;
  note: string;
}

@Entry
@Component
struct GalleryPage {
  @State mode: string = 'media'; // 'media' | 'tokens'
  @State items: MediaItem[] = [];
  @State loading: boolean = true;
  @State selectedGame: string = 'ALL';
  @State filterGames: GameEntry[] = [];
  @State lightbox: MediaItem | null = null;
  @State toast: string = '';
  private toastTimer: number = -1;

  private readonly bgSwatches: Swatch[] = [
    { name: 'Bg.base', value: Bg.base, note: 'obsidian app base' },
    { name: 'Bg.elevated', value: Bg.elevated, note: 'panels, sheets' },
    { name: 'Bg.card', value: Bg.card, note: 'card at rest' },
    { name: 'Surface.glassDark', value: Surface.glassDark, note: 'BlurStyle.Thick modal' }
  ];

  private readonly semanticSwatches: Swatch[] = [
    { name: 'Semantic.accent', value: Semantic.accent, note: 'Switch 1 / primary CTA' },
    { name: 'Semantic.coral', value: Semantic.coral, note: 'Switch 2 / REC / press' },
    { name: 'Semantic.success', value: Semantic.success, note: '60 fps / runnable' },
    { name: 'Semantic.warning', value: Semantic.warning, note: 'locked / marginal fps' }
  ];

  aboutToAppear(): void {
    this.scanMedia();
  }

  private showToast(msg: string): void {
    this.toast = msg;
    if (this.toastTimer >= 0) clearTimeout(this.toastTimer);
    this.toastTimer = setTimeout(() => {
      this.toast = '';
      this.toastTimer = -1;
    }, 2800);
  }

  /** Watchdog-safe chunked scan of captured frames and screenshots (yields with 1 ms, never 0). */
  private scanMedia(): void {
    const ctx = this.getUIContext().getHostContext();
    const files: string = ctx?.filesDir ?? '';
    if (!files.length) {
      this.loading = false;
      return;
    }
    this.loading = true;
    const games: GameEntry[] = listGameNames(files);
    this.filterGames = games;
    const nameMap: Map<string, string> = new Map();
    for (const g of games) nameMap.set(g.titleId, displayName(g));

    const queue: string[] = [];
    const base: string = gamesDir(files);
    for (const g of games) {
      queue.push(`${base}/${g.titleId}/reports`);
    }
    queue.push(`${files}/screenshots`);

    const found: MediaItem[] = [];
    const step: () => void = () => {
      let ops: number = 0;
      while (queue.length > 0 && ops < 40) {
        const dir: string = queue.shift() as string;
        ops++;
        let entries: string[] = [];
        try {
          entries = fs.listFileSync(dir);
        } catch (e) {
          continue;
        }
        for (const entry of entries) {
          const full: string = `${dir}/${entry}`;
          try {
            const st = fs.statSync(full);
            if (st.isDirectory()) {
              if (entry === 'frames' || /^\d+$/.test(entry)) {
                queue.push(full);
              }
            } else if (/\.(jpe?g|png|webp)$/i.test(entry)) {
              const m = full.match(/\/games\/([0-9A-Fa-f]{16})\//);
              const tid: string = m ? m[1] : 'SCREENSHOT';
              const gName: string = nameMap.get(tid) ?? (tid === 'SCREENSHOT' ? '截图' : tid);
              found.push({
                id: full,
                titleId: tid,
                gameName: gName,
                filePath: full,
                uri: imageUriFor(full),
                label: entry,
                mtime: st.mtime
              });
            }
          } catch (e) {
            // ignore vanished entries
          }
        }
      }
      if (queue.length > 0) {
        setTimeout(step, 1);
        return;
      }
      found.sort((a: MediaItem, b: MediaItem): number => b.mtime - a.mtime);
      this.items = found;
      this.loading = false;
    };
    setTimeout(step, 10);
  }

  private visibleItems(): MediaItem[] {
    if (this.selectedGame === 'ALL') return this.items;
    return this.items.filter((m: MediaItem): boolean => m.titleId === this.selectedGame);
  }

  private async exportImage(item: MediaItem): Promise<void> {
    const ctx = this.getUIContext().getHostContext();
    if (!ctx) return;
    try {
      const opt = new picker.DocumentSaveOptions();
      opt.newFileNames = [`nxohos-${item.titleId}-${item.label}`];
      const p = new picker.DocumentViewPicker(ctx);
      const uris: string[] = await p.save(opt);
      if (!uris || uris.length === 0) return;
      const src = fs.openSync(item.filePath, fs.OpenMode.READ_ONLY);
      const dst = fs.openSync(uris[0], fs.OpenMode.READ_WRITE | fs.OpenMode.CREATE | fs.OpenMode.TRUNC);
      try {
        const buf: ArrayBuffer = new ArrayBuffer(65536);
        let got: number = fs.readSync(src.fd, buf);
        while (got > 0) {
          fs.writeSync(dst.fd, buf, { length: got });
          got = fs.readSync(src.fd, buf);
        }
      } finally {
        fs.closeSync(src);
        fs.closeSync(dst);
      }
      this.showToast('已导出图片到所选位置');
    } catch (e) {
      this.showToast('导出图片失败');
    }
  }

  @Builder
  mediaGrid() {
    Column({ space: Space.s3 }) {
      // Game filter pills
      if (this.filterGames.length > 0) {
        Scroll() {
          Row({ space: Space.s2 }) {
            Button(`全部 (${this.items.length})`)
              .fontSize(Font.caption)
              .fontWeight(this.selectedGame === 'ALL' ? FontWeight.Bold : FontWeight.Regular)
              .fontColor(this.selectedGame === 'ALL' ? TextToken.inverse : TextToken.secondary)
              .backgroundColor(this.selectedGame === 'ALL' ? Semantic.accent : Bg.card)
              .borderRadius(Radius.full)
              .height(30)
              .padding({ left: 12, right: 12 })
              .onClick(() => { this.selectedGame = 'ALL'; })

            ForEach(this.filterGames, (g: GameEntry) => {
              Button(displayName(g))
                .fontSize(Font.caption)
                .fontWeight(this.selectedGame === g.titleId ? FontWeight.Bold : FontWeight.Regular)
                .fontColor(this.selectedGame === g.titleId ? TextToken.inverse : TextToken.secondary)
                .backgroundColor(this.selectedGame === g.titleId ? Semantic.accent : Bg.card)
                .borderRadius(Radius.full)
                .height(30)
                .padding({ left: 12, right: 12 })
                .onClick(() => { this.selectedGame = g.titleId; })
            }, (g: GameEntry) => g.titleId)
          }
          .padding({ left: Space.s5, right: Space.s5 })
        }
        .scrollable(ScrollDirection.Horizontal)
        .scrollBar(BarState.Off)
        .width('100%')
      }

      if (this.loading) {
        Column({ space: Space.s2 }) {
          LoadingProgress().width(32).height(32).color(Semantic.accent)
          Text('正在扫描游戏画面…').fontSize(Font.caption).fontColor(TextToken.secondary)
        }
        .width('100%')
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
      } else if (this.visibleItems().length === 0) {
        Column({ space: Space.s3 }) {
          Text('还没有捕获的游戏画面')
            .fontSize(Font.title)
            .fontWeight(FontWeight.Bold)
            .fontColor(TextToken.primary)
          Text('在游戏内打开快捷菜单点击「故障上报（存档 + 日志）」后，捕获的精彩瞬间会展示在这里。')
            .fontSize(Font.label)
            .fontColor(TextToken.secondary)
            .textAlign(TextAlign.Center)
            .constraintSize({ maxWidth: 460 })
        }
        .width('100%')
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
        .padding(Space.s5)
      } else {
        Grid() {
          ForEach(this.visibleItems(), (item: MediaItem) => {
            GridItem() {
              Stack({ alignContent: Alignment.BottomStart }) {
                Image(item.uri)
                  .width('100%')
                  .height('100%')
                  .objectFit(ImageFit.Cover)
                  .interpolation(ImageInterpolation.High)

                Column({ space: 2 }) {
                  Row({ space: 6 }) {
                    if (item.titleId !== 'SCREENSHOT') {
                      Text(isSwitch2(item.titleId) ? 'S2' : 'S1')
                        .fontSize(9)
                        .fontWeight(FontWeight.Bold)
                        .fontColor(isSwitch2(item.titleId) ? Platform.s2Text : Platform.s1Text)
                        .padding({ left: 5, right: 5, top: 1, bottom: 1 })
                        .backgroundColor(isSwitch2(item.titleId) ? Platform.s2Bg : Platform.s1Bg)
                        .borderRadius(4)
                    }
                    Text(item.gameName)
                      .fontSize(Font.caption)
                      .fontWeight(FontWeight.Medium)
                      .fontColor(TextToken.primary)
                      .maxLines(1)
                      .textOverflow({ overflow: TextOverflow.Ellipsis })
                      .layoutWeight(1)
                  }
                  Text(item.label)
                    .fontSize(Font.micro)
                    .fontColor(TextToken.secondary)
                    .maxLines(1)
                }
                .width('100%')
                .padding({ left: 10, right: 10, top: 16, bottom: 8 })
                .linearGradient({
                  angle: 180,
                  colors: [['rgba(8,12,20,0.0)', 0.0], ['rgba(8,12,20,0.84)', 1.0]]
                })
              }
              .width('100%')
              .aspectRatio(16 / 9)
              .borderRadius(Radius.md)
              .clip(true)
              .backgroundColor(Bg.card)
              .border({ width: 1, color: Surface.hairlineTop, radius: Radius.md })
              .onClick(() => { this.lightbox = item; })
            }
          }, (item: MediaItem) => item.id)
        }
        .columnsTemplate('1fr 1fr 1fr')
        .columnsGap(Space.s3)
        .rowsGap(Space.s3)
        .width('100%')
        .layoutWeight(1)
        .padding({ left: Space.s5, right: Space.s5, bottom: Space.s5 })
        .scrollBar(BarState.Auto)
      }
    }
    .width('100%')
    .layoutWeight(1)
  }

  @Builder
  tokenShowcase() {
    Scroll() {
      Column({ space: Space.s4 }) {
        Text('NXOHOS Obsidian Console Glass — Token Proof')
          .fontSize(Font.title).fontWeight(FontWeight.Bold).fontColor(TextToken.primary)

        Row({ space: Space.s3 }) {
          ForEach(this.bgSwatches, (s: Swatch) => {
            Column({ space: 4 }) {
              Column()
                .width('100%').height(40).backgroundColor(s.value).borderRadius(Radius.sm)
                .border({ width: 1, color: Surface.hairlineTop, radius: Radius.sm })
              Text(s.name).fontSize(Font.caption).fontColor(TextToken.primary)
              Text(s.note).fontSize(Font.micro).fontColor(TextToken.tertiary)
            }.layoutWeight(1).alignItems(HorizontalAlign.Start)
          }, (s: Swatch) => s.name)
        }.width('100%')

        Row({ space: Space.s3 }) {
          ForEach(this.semanticSwatches, (s: Swatch) => {
            Column({ space: 4 }) {
              Column()
                .width('100%').height(36).backgroundColor(s.value).borderRadius(Radius.sm)
              Text(s.name).fontSize(Font.caption).fontColor(TextToken.primary)
              Text(s.note).fontSize(Font.micro).fontColor(TextToken.tertiary)
            }.layoutWeight(1).alignItems(HorizontalAlign.Start)
          }, (s: Swatch) => s.name)
        }.width('100%')

        Row({ space: Space.s2 }) {
          ForEach(CoverPalette.colors, (c: string) => {
            Column().width(48).height(48).backgroundColor(c).borderRadius(Radius.md)
              .border({ width: 1, color: Surface.hairlineTop, radius: Radius.md })
          }, (c: string) => c)
        }
      }
      .width('100%')
      .padding(Space.s5)
      .alignItems(HorizontalAlign.Start)
    }
    .width('100%')
    .layoutWeight(1)
  }

  build() {
    Stack() {
      Column({ space: Space.s3 }) {
        // Header bar
        Row({ space: Space.s3 }) {
          Button('← 返回')
            .fontSize(Font.label)
            .fontColor(TextToken.primary)
            .backgroundColor(Bg.card)
            .border({ width: 1, color: Surface.hairlineSoft, radius: Radius.full })
            .borderRadius(Radius.full)
            .height(34)
            .padding({ left: 14, right: 14 })
            .onClick(() => { router.back(); })

          Text(this.mode === 'media' ? '精彩瞬间 · 图库' : '设计系统 · Tokens')
            .fontSize(Font.title)
            .fontWeight(FontWeight.Bold)
            .fontColor(TextToken.primary)

          Blank()

          Row({ space: 4 }) {
            Button('媒体图库')
              .fontSize(Font.caption)
              .fontColor(this.mode === 'media' ? TextToken.inverse : TextToken.secondary)
              .backgroundColor(this.mode === 'media' ? Semantic.accent : 'rgba(0,0,0,0)')
              .borderRadius(Radius.full)
              .height(28)
              .padding({ left: 12, right: 12 })
              .onClick(() => { this.mode = 'media'; })
            Button('设计规范')
              .fontSize(Font.caption)
              .fontColor(this.mode === 'tokens' ? TextToken.inverse : TextToken.secondary)
              .backgroundColor(this.mode === 'tokens' ? Semantic.accent : 'rgba(0,0,0,0)')
              .borderRadius(Radius.full)
              .height(28)
              .padding({ left: 12, right: 12 })
              .onClick(() => { this.mode = 'tokens'; })
          }
          .padding(3)
          .backgroundColor(Surface.glassCard)
          .borderRadius(Radius.full)
          .border({ width: 1, color: Surface.hairlineSoft })
        }
        .width('100%')
        .height(Size.topBar)
        .padding({ left: Space.s5, right: Space.s5 })
        .backgroundColor(Surface.glassBar)
        .backgroundBlurStyle(BlurStyle.Thin)
        .border({ width: { bottom: 1 }, color: Surface.hairlineSoft })

        if (this.mode === 'media') {
          this.mediaGrid()
        } else {
          this.tokenShowcase()
        }
      }
      .width('100%')
      .height('100%')

      // Lightbox Overlay
      if (this.lightbox !== null) {
        Stack({ alignContent: Alignment.Center }) {
          Column()
            .width('100%')
            .height('100%')
            .backgroundColor('rgba(4,7,14,0.92)')
            .onClick(() => { this.lightbox = null; })

          Column({ space: Space.s3 }) {
            Row({ space: Space.s3 }) {
              Text(`${this.lightbox.gameName} · ${this.lightbox.label}`)
                .fontSize(Font.label)
                .fontWeight(FontWeight.Medium)
                .fontColor(TextToken.primary)
                .layoutWeight(1)
              Button('导出图片')
                .fontSize(Font.caption)
                .fontWeight(FontWeight.Bold)
                .fontColor(TextToken.inverse)
                .backgroundColor(Semantic.accent)
                .borderRadius(Radius.full)
                .height(32)
                .padding({ left: 14, right: 14 })
                .onClick(() => {
                  if (this.lightbox !== null) this.exportImage(this.lightbox);
                })
              Button('✕')
                .fontSize(Font.label)
                .fontColor(TextToken.primary)
                .backgroundColor(Bg.card)
                .borderRadius(Radius.full)
                .width(32)
                .height(32)
                .onClick(() => { this.lightbox = null; })
            }
            .width('88%')

            Image(this.lightbox.uri)
              .width('88%')
              .height('74%')
              .objectFit(ImageFit.Contain)
              .borderRadius(Radius.md)
          }
          .width('100%')
          .alignItems(HorizontalAlign.Center)
        }
        .width('100%')
        .height('100%')
        .zIndex(Z.modal)
      }

      if (this.toast.length > 0) {
        Text(this.toast)
          .fontSize(Font.caption)
          .fontColor(TextToken.primary)
          .backgroundColor(Surface.glassDark)
          .border({ width: 1, color: Surface.hairlineTop, radius: Radius.full })
          .borderRadius(Radius.full)
          .padding({ left: 16, right: 16, top: 8, bottom: 8 })
          .position({ bottom: 20, left: '50%' })
          .translate({ x: '-50%' })
          .zIndex(Z.toast)
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Bg.base)
  }
}
