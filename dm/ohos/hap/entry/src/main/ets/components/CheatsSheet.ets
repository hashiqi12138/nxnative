/*
 * CheatsSheet.ets - In-game Atmosphère Cheat VM overlay panel.
 *
 * Connects directly to hle_cheats.c through libdmhost.so NAPI exports:
 *  - Master switch & safe-mode recovery banner
 *  - Live search, section headers, per-cheat toggles, master badges, broken/dead diagnostics
 *  - Editable value cheats (setCheatValue)
 *  - One-tap .txt import into <gameRoot>/cheats/<buildId>.txt + hot reload without restarting
 */

import dmhost from 'libdmhost.so';
import { common } from '@kit.AbilityKit';
import { Bg, Surface, Control, Text as TextToken, Semantic, Space, Font, Radius, Z } from '../theme/Tokens';
import { importCheatToDir, cheatsDirOf } from '../common/CheatFiles';

export interface CheatRowItem {
  index: number;
  name: string;
  section: string;
  note: string;
  why: string;
  /** 0=plain, 1=master, 2=broken/dead, 3=label */
  kind: number;
  flags: number;
  on: boolean;
  pair: number;
  hasValue: boolean;
  value: string;
  bounds: string;
}

export interface CheatOtherFile {
  file: string;
  version: string;
}

export interface CheatsStateSnapshot {
  found: boolean;
  buildId: string;
  version: string;
  dirPath: string;
  master: boolean;
  safeMode: boolean;
  report: string;
  cheats: CheatRowItem[];
  others: CheatOtherFile[];
}

export function readCheatsSnapshot(): CheatsStateSnapshot {
  try {
    const raw: Object = dmhost.getCheatsState() as Object;
    if (raw && typeof raw === 'object') {
      const s: CheatsStateSnapshot = raw as CheatsStateSnapshot;
      return {
        found: s.found === true,
        buildId: typeof s.buildId === 'string' ? s.buildId : '',
        version: typeof s.version === 'string' ? s.version : '',
        dirPath: typeof s.dirPath === 'string' ? s.dirPath : '',
        master: s.master === true,
        safeMode: s.safeMode === true,
        report: typeof s.report === 'string' ? s.report : '',
        cheats: Array.isArray(s.cheats) ? s.cheats : [],
        others: Array.isArray(s.others) ? s.others : []
      };
    }
  } catch (_e) {
    // ignore
  }
  return {
    found: false,
    buildId: '',
    version: '',
    dirPath: '',
    master: true,
    safeMode: false,
    report: '',
    cheats: [],
    others: []
  };
}

export function cheatsSummaryBadge(s: CheatsStateSnapshot): string {
  let total: number = 0;
  let active: number = 0;
  for (let i = 0; i < s.cheats.length; i++) {
    const c: CheatRowItem = s.cheats[i];
    if (c.kind === 3) continue; // label
    total++;
    if (c.on && c.kind !== 2) active++;
  }
  if (total === 0) return '未加载';
  if (!s.master) return `已暂停 (${active}/${total})`;
  return `${active}/${total} 启用`;
}

@Component
export struct CheatsSheet {
  @Prop @Watch('onVisibleChange') visible: boolean = false;
  @Prop gameRoot: string = '';
  @Prop gameTitle: string = '';
  onClose: () => void = () => {};
  onStateChanged: () => void = () => {};

  @State state: CheatsStateSnapshot = readCheatsSnapshot();
  @State search: string = '';
  @State statusMsg: string = '';
  @State editingIndex: number = -1;
  @State editingText: string = '';
  @State busy: boolean = false;

  onVisibleChange(): void {
    if (this.visible) {
      this.refresh();
    } else {
      this.editingIndex = -1;
    }
  }

  private refresh(): void {
    this.state = readCheatsSnapshot();
    this.onStateChanged();
  }

  private filteredCheats(): CheatRowItem[] {
    const q: string = this.search.trim().toLowerCase();
    if (q.length === 0) return this.state.cheats;
    const out: CheatRowItem[] = [];
    for (let i = 0; i < this.state.cheats.length; i++) {
      const c: CheatRowItem = this.state.cheats[i];
      if (c.name.toLowerCase().indexOf(q) >= 0 || c.section.toLowerCase().indexOf(q) >= 0) {
        out.push(c);
      }
    }
    return out;
  }

  private resolvedCheatsDir(): string {
    if (this.state.dirPath.length > 0) return this.state.dirPath;
    if (this.gameRoot.length > 0) return cheatsDirOf(this.gameRoot);
    return '';
  }

  private async importTxt(): Promise<void> {
    const targetDir: string = this.resolvedCheatsDir();
    if (this.busy || targetDir.length === 0) return;
    const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
    if (!ctx) return;
    this.busy = true;
    try {
      const saved: string = await importCheatToDir(ctx, targetDir, this.state.buildId);
      if (saved.length > 0) {
        dmhost.reloadCheats();
        this.refresh();
        this.statusMsg = `已导入 ${saved} 并重新加载`;
      }
    } catch (e) {
      this.statusMsg = '导入失败：' + (e instanceof Error ? e.message : JSON.stringify(e));
    } finally {
      this.busy = false;
    }
  }

  private applyValueEdit(index: number): void {
    const ok: boolean = dmhost.setCheatValue(index, this.editingText.trim()) as boolean;
    this.editingIndex = -1;
    this.refresh();
    this.statusMsg = ok ? '数值已更新' : '数值无效或超出范围';
  }

  build() {
    if (this.visible) {
      Stack({ alignContent: Alignment.Center }) {
        // Scrim
        Column()
          .width('100%')
          .height('100%')
          .backgroundColor('rgba(0,0,0,0.68)')
          .onClick(() => this.onClose())

        // Modal Glass Card
        Column({ space: Space.s3 }) {
          // Header
          Row({ space: Space.s2 }) {
            Column({ space: 2 }) {
              Row({ space: Space.s2 }) {
                Text('金手指 (Atmosphère)')
                  .fontSize(Font.title)
                  .fontWeight(FontWeight.Bold)
                  .fontColor(TextToken.primary)
                Text(cheatsSummaryBadge(this.state))
                  .fontSize(Font.micro)
                  .fontWeight(FontWeight.Bold)
                  .fontColor(this.state.master ? Semantic.accent : Semantic.warning)
                  .padding({ left: 8, right: 8, top: 3, bottom: 3 })
                  .backgroundColor(this.state.master ? Semantic.accentSoft : Semantic.warningSoft)
                  .borderRadius(Radius.full)
              }
              Text(`${this.gameTitle}${this.state.buildId.length > 0 ? ' · Build ' + this.state.buildId : ''}${this.state.version.length > 0 ? ' (' + this.state.version + ')' : ''}`)
                .fontSize(Font.caption)
                .fontColor(TextToken.tertiary)
                .maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
            }
            .layoutWeight(1)
            .alignItems(HorizontalAlign.Start)

            Button('关闭')
              .fontSize(Font.caption)
              .fontColor(TextToken.primary)
              .backgroundColor(Bg.elevated)
              .border({ width: 1, color: Surface.hairlineTop, radius: Radius.full })
              .borderRadius(Radius.full)
              .height(32)
              .padding({ left: 14, right: 14 })
              .onClick(() => this.onClose())
          }
          .width('100%')

          // Controls bar: Master switch + Import + Reload
          Row({ space: Space.s2 }) {
            Row({ space: Space.s2 }) {
              Text('总开关')
                .fontSize(Font.caption)
                .fontColor(TextToken.secondary)
              Toggle({ type: ToggleType.Switch, isOn: this.state.master })
                .selectedColor(Semantic.accent)
                .onChange((isOn: boolean) => {
                  dmhost.setCheatsMaster(isOn);
                  this.refresh();
                })
            }
            .padding({ left: 10, right: 10, top: 4, bottom: 4 })
            .backgroundColor(Bg.card)
            .borderRadius(Radius.md)
            .border({ width: 1, color: Surface.hairlineSoft })

            Button(this.busy ? '导入中…' : '+ 导入 .txt')
              .fontSize(Font.caption)
              .fontWeight(FontWeight.Bold)
              .fontColor(TextToken.inverse)
              .backgroundColor(Semantic.accent)
              .borderRadius(Radius.md)
              .height(34)
              .padding({ left: 12, right: 12 })
              .enabled(!this.busy && this.resolvedCheatsDir().length > 0)
              .onClick(() => this.importTxt())

            Button('重新加载')
              .fontSize(Font.caption)
              .fontColor(TextToken.primary)
              .backgroundColor(Bg.card)
              .border({ width: 1, color: Surface.hairlineTop, radius: Radius.md })
              .borderRadius(Radius.md)
              .height(34)
              .padding({ left: 12, right: 12 })
              .onClick(() => {
                dmhost.reloadCheats();
                this.refresh();
                this.statusMsg = '已重新加载金手指文件';
              })

            Blank()
          }
          .width('100%')

          // Safe mode recovery banner
          if (this.state.safeMode) {
            Row({ space: Space.s2 }) {
              Text('上次运行非正常退出，已进入安全模式（全部暂停）。')
                .fontSize(Font.caption)
                .fontColor(Semantic.warning)
                .layoutWeight(1)
              Button('恢复启用')
                .fontSize(Font.caption)
                .fontColor(TextToken.inverse)
                .backgroundColor(Semantic.warning)
                .borderRadius(Radius.sm)
                .height(28)
                .padding({ left: 10, right: 10 })
                .onClick(() => {
                  dmhost.restoreCheatsSafe();
                  this.refresh();
                  this.statusMsg = '已恢复上次启用的金手指';
                })
            }
            .width('100%')
            .padding(Space.s2)
            .backgroundColor(Semantic.warningSoft)
            .border({ width: 1, color: Semantic.warning, radius: Radius.md })
            .borderRadius(Radius.md)
          }

          if (this.statusMsg.length > 0) {
            Text(this.statusMsg)
              .fontSize(Font.caption)
              .fontColor(Semantic.accentHover)
              .width('100%')
              .textAlign(TextAlign.Start)
          }

          // Search box when cheats exist
          if (this.state.cheats.length > 0) {
            TextInput({ text: this.search, placeholder: '搜索金手指名称或分类…' })
              .fontSize(Font.caption)
              .fontColor(TextToken.primary)
              .placeholderColor(TextToken.tertiary)
              .backgroundColor(Bg.card)
              .borderRadius(Radius.md)
              .height(36)
              .width('100%')
              .onChange((v: string) => { this.search = v; })
          }

          // Cheats list or empty guidance
          Scroll() {
            Column({ space: Space.s2 }) {
              if (this.state.cheats.length === 0) {
                Column({ space: Space.s2 }) {
                  Text('当前版本尚无可用金手指')
                    .fontSize(Font.body)
                    .fontWeight(FontWeight.Medium)
                    .fontColor(TextToken.primary)
                  Text(this.state.buildId.length > 0
                    ? `点击上方「+ 导入 .txt」选择 Atmosphère 金手指文件，应用会自动保存为 ${this.state.buildId}.txt 并立即热加载生效。`
                    : '点击上方「+ 导入 .txt」选择 Atmosphère 金手指文件（文件名需匹配当前游戏的 16 位 Build ID）。')
                    .fontSize(Font.caption)
                    .fontColor(TextToken.secondary)
                    .lineHeight(Font.captionLine + 2)

                  if (this.state.others.length > 0) {
                    Text(`目录中检测到 ${this.state.others.length} 个其他版本的金手指文件：`)
                      .fontSize(Font.caption)
                      .fontColor(Semantic.warning)
                      .margin({ top: Space.s1 })
                    ForEach(this.state.others, (o: CheatOtherFile) => {
                      Text(`• ${o.file}${o.version.length > 0 ? ' (' + o.version + ')' : ''}`)
                        .fontSize(Font.micro)
                        .fontColor(TextToken.tertiary)
                    }, (o: CheatOtherFile, idx: number) => `oth_${idx}_${o.file}`)
                  }
                }
                .width('100%')
                .padding(Space.s4)
                .backgroundColor(Control.cardBg)
                .border({ width: 1, color: Control.cardBorder, radius: Radius.md })
                .borderRadius(Radius.md)
                .alignItems(HorizontalAlign.Start)
              } else {
                ForEach(this.filteredCheats(), (c: CheatRowItem) => {
                  if (c.kind === 3) {
                    // Section / label row
                    Text(c.name)
                      .fontSize(Font.caption)
                      .fontWeight(FontWeight.Bold)
                      .fontColor(Semantic.accent)
                      .width('100%')
                      .padding({ left: Space.s2, top: Space.s2, bottom: 2 })
                  } else {
                    Column({ space: Space.s2 }) {
                      Row({ space: Space.s2 }) {
                        Column({ space: 2 }) {
                          Row({ space: 6 }) {
                            Text(c.name)
                              .fontSize(Font.label)
                              .fontWeight(c.on ? FontWeight.Medium : FontWeight.Regular)
                              .fontColor(c.kind === 2 ? TextToken.tertiary : TextToken.primary)
                              .maxLines(2)
                              .textOverflow({ overflow: TextOverflow.Ellipsis })
                              .layoutWeight(1)
                            if (c.kind === 1) {
                              Text('MASTER')
                                .fontSize(Font.micro)
                                .fontWeight(FontWeight.Bold)
                                .fontColor(Semantic.accent)
                                .padding({ left: 6, right: 6, top: 2, bottom: 2 })
                                .backgroundColor(Semantic.accentSoft)
                                .borderRadius(Radius.sm)
                            }
                          }
                          .width('100%')

                          if (c.section.length > 0 || c.note.length > 0) {
                            Text(`${c.section}${c.section.length > 0 && c.note.length > 0 ? ' · ' : ''}${c.note}`)
                              .fontSize(Font.micro)
                              .fontColor(TextToken.tertiary)
                              .maxLines(2)
                              .textOverflow({ overflow: TextOverflow.Ellipsis })
                          }

                          if (c.why.length > 0) {
                            Text(c.why)
                              .fontSize(Font.micro)
                              .fontColor(Semantic.warning)
                          }
                        }
                        .layoutWeight(1)
                        .alignItems(HorizontalAlign.Start)

                        if (c.kind === 0) {
                          Toggle({ type: ToggleType.Switch, isOn: c.on })
                            .selectedColor(Semantic.accent)
                            .onChange(() => {
                              dmhost.toggleCheat(c.index);
                              this.refresh();
                            })
                        } else if (c.kind === 1) {
                          Text('常驻')
                            .fontSize(Font.caption)
                            .fontColor(Semantic.accent)
                        } else {
                          Text('不可用')
                            .fontSize(Font.caption)
                            .fontColor(TextToken.tertiary)
                        }
                      }
                      .width('100%')
                      .onClick(() => {
                        if (c.kind === 0) {
                          dmhost.toggleCheat(c.index);
                          this.refresh();
                        }
                      })

                      if (c.hasValue) {
                        if (this.editingIndex === c.index) {
                          Row({ space: Space.s2 }) {
                            TextInput({ text: this.editingText, placeholder: c.bounds.length > 0 ? c.bounds : '输入数值' })
                              .fontSize(Font.caption)
                              .height(32)
                              .layoutWeight(1)
                              .onChange((v: string) => { this.editingText = v; })
                            Button('应用')
                              .fontSize(Font.caption)
                              .fontColor(TextToken.inverse)
                              .backgroundColor(Semantic.accent)
                              .borderRadius(Radius.sm)
                              .height(30)
                              .onClick(() => this.applyValueEdit(c.index))
                            Button('取消')
                              .fontSize(Font.caption)
                              .fontColor(TextToken.secondary)
                              .backgroundColor(Bg.elevated)
                              .borderRadius(Radius.sm)
                              .height(30)
                              .onClick(() => { this.editingIndex = -1; })
                          }
                          .width('100%')
                        } else {
                          Row({ space: Space.s2 }) {
                            Text(`当前数值：${c.value}${c.bounds.length > 0 ? ' (' + c.bounds + ')' : ''}`)
                              .fontSize(Font.micro)
                              .fontColor(TextToken.secondary)
                              .layoutWeight(1)
                            Button('修改数值')
                              .fontSize(Font.micro)
                              .fontColor(Semantic.accent)
                              .backgroundColor(Semantic.accentSoft)
                              .borderRadius(Radius.sm)
                              .height(26)
                              .padding({ left: 8, right: 8 })
                              .onClick(() => {
                                this.editingIndex = c.index;
                                this.editingText = c.value;
                              })
                          }
                          .width('100%')
                        }
                      }
                    }
                    .width('100%')
                    .padding({ left: Space.s3, right: Space.s3, top: Space.s2, bottom: Space.s2 })
                    .backgroundColor(c.on ? 'rgba(56,189,248,0.08)' : Control.cardBg)
                    .border({
                      width: 1,
                      color: c.on ? 'rgba(56,189,248,0.32)' : Surface.hairlineSoft,
                      radius: Radius.md
                    })
                    .borderRadius(Radius.md)
                  }
                }, (c: CheatRowItem) => `${c.index}_${c.name}_${c.on ? '1' : '0'}_${c.value}_${this.editingIndex === c.index ? 'e' : 'v'}`)
              }
            }
            .width('100%')
          }
          .layoutWeight(1)
          .scrollBar(BarState.Auto)
        }
        .width('86%')
        .height('84%')
        .constraintSize({ maxWidth: 680 })
        .padding(Space.s5)
        .backgroundColor(Bg.base)
        .border({ width: 1, color: Surface.hairlineTop, radius: Radius.lg })
        .borderRadius(Radius.lg)
      }
      .width('100%')
      .height('100%')
      .zIndex(Z.modal)
    }
  }
}
