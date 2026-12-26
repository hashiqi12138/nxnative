/*
 * RemotePacksSection.ets - Dedicated full-height Download Library view (S4 redesigned).
 * Lives on its own tab in LibraryPage so it never crushes or clips the installed game cards.
 */

import dmhost from 'libdmhost.so';
import { preferences } from '@kit.ArkData';
import { Bg, Text as TextToken, Semantic, Space, Font, Radius, Size } from '../theme/Tokens';
import { RemotePack, DiscoveredServer, PREF_SOURCE, listRemote, discoverLanServers, remoteDisplayName } from '../pages/RemoteLibrary';
import { RemoteDownloads, PackProgress, PackState, speedLabel, etaLabel, sizeLabel } from './RemoteDownloads';

@Component
export struct RemotePacksSection {
  onImported: () => void = () => {};
  onOpenSettings: () => void = () => {};

  @State rows: PackProgress[] = [];
  @State source: string = '';
  @State hostName: string = '';
  @State listing: boolean = false;
  @State scanning: boolean = false;
  @State discovered: DiscoveredServer[] = [];
  @State status: string = '';
  @State failed: boolean = false;
  private tick: number = -1;

  aboutToAppear(): void {
    const bump: () => void = () => {
      this.rows = RemoteDownloads.list().slice();
      if (RemoteDownloads.busy() && this.tick < 0) {
        this.tick = setInterval(() => { this.rows = RemoteDownloads.list().slice(); }, 250);
      } else if (!RemoteDownloads.busy() && this.tick >= 0) {
        clearInterval(this.tick); this.tick = -1;
      }
    };
    RemoteDownloads.subscribe(bump);
    this.load();
  }

  aboutToDisappear(): void {
    if (this.tick >= 0) { clearInterval(this.tick); this.tick = -1; }
  }

  private async load(): Promise<void> {
    this.source = '';
    this.hostName = '';
    this.rows = [];
    this.failed = false;
    await this.scanLan(true);
  }

  private async connectDiscovered(srv: DiscoveredServer): Promise<void> {
    try {
      const ctx = this.getUIContext().getHostContext();
      if (!ctx) return;
      this.source = srv.url;
      this.hostName = srv.name;
      this.discovered = [];
      dmhost.log(`remote: auto-paired ${srv.name} (${srv.url})`);
      RemoteDownloads.attach(this.source, ctx.filesDir, ctx.cacheDir);
      await this.refresh();
    } catch (_e) {
      this.status = '连接自动发现的电脑端失败';
      this.failed = true;
    }
  }

  async scanLan(autoConnectSingle: boolean = false): Promise<void> {
    if (this.scanning) return;
    this.scanning = true;
    this.failed = false;
    this.status = '正在自动发现同局域网电脑端 nx2ohos Studio…';
    try {
      const servers: DiscoveredServer[] = await discoverLanServers(2200);
      this.discovered = servers;
      dmhost.log(`remote: LAN discovery found ${servers.length} server(s)`);
      if (autoConnectSingle && servers.length === 1) {
        await this.connectDiscovered(servers[0]);
      } else if (servers.length === 0) {
        this.source = '';
        this.hostName = '';
        this.rows = [];
        this.status = '未找到电脑端 nx2ohos Studio，请确认手机与电脑在同一 Wi-Fi 并已在电脑端开启「局域网分发」。';
      } else {
        this.status = `发现 ${servers.length} 台电脑端服务，点击即可直连`;
      }
    } finally {
      this.scanning = false;
    }
  }

  async refresh(): Promise<void> {
    if (!this.source.length || this.listing) return;
    this.listing = true;
    this.status = '正在连接服务器…';
    this.failed = false;
    try {
      const packs: RemotePack[] = await listRemote(this.source);
      RemoteDownloads.setPacks(packs);
      this.rows = RemoteDownloads.list().slice();
      this.status = packs.length ? '' : '这台服务器上还没有 .nxpk 游戏包';
    } catch (e) {
      this.rows = [];
      this.failed = true;
      this.status = '无法连接服务器：' + (e instanceof Error ? e.message : JSON.stringify(e));
    } finally {
      this.listing = false;
    }
  }

  private async download(title: string): Promise<void> {
    await RemoteDownloads.start(title);
    this.rows = RemoteDownloads.list().slice();
    if (RemoteDownloads.list().some((r: PackProgress): boolean => r.state === PackState.Installed)) {
      this.onImported();
    }
  }

  private friendlyName(r: PackProgress): string {
    // The server reads the game's own names out of the container's nx2a-data.json (pack_server.pack_titles), so the
    // row shows the publisher's Chinese title where the pack has one. A pack or a server without them falls back to
    // the file name. This replaces a six-entry table of title IDs that only ever knew the games it was typed for.
    return remoteDisplayName(r.pack);
  }

  private paceLabel(r: PackProgress): string {
    if (r.state !== PackState.Downloading) return '';
    const sp: string = speedLabel(r.speed);
    const eta: string = etaLabel(r.total - r.got, r.speed);
    if (!sp.length) return '';
    return eta.length ? (sp + ' · 剩余 ' + eta) : sp;
  }

  build() {
    Column({ space: Space.s3 }) {
      if (!this.source.length) {
        // Calm glass radar card matching v3 prototype (zero raw IP/port jargon or text walls)
        Column({ space: Space.s4 }) {
          Row({ space: Space.s4 }) {
            Stack({ alignContent: Alignment.Center }) {
              Circle({ width: 54, height: 54 })
                .stroke(this.scanning ? 'rgba(56,189,248,0.48)' : 'rgba(255,255,255,0.16)')
                .strokeWidth(1.2)
                .fill('rgba(0,0,0,0)')
              Circle({ width: 34, height: 34 })
                .stroke(this.scanning ? 'rgba(52,211,153,0.48)' : 'rgba(255,255,255,0.12)')
                .strokeWidth(1.2)
                .fill('rgba(0,0,0,0)')
              Circle({ width: 12, height: 12 })
                .fill(this.scanning ? Semantic.accent : (this.discovered.length > 0 ? Semantic.success : TextToken.tertiary))
            }
            .width(54)
            .height(54)
            .flexShrink(0)

            Column({ space: 4 }) {
              Text(this.scanning ? '正在搜索同一 Wi-Fi 下的电脑…'
                : (this.discovered.length > 0 ? '已发现电脑端 nx2ohos Studio' : '等待连接电脑端 Studio'))
                .fontSize(Font.body + 1)
                .fontWeight(FontWeight.Bold)
                .fontColor('#FFFFFF')
              Text(this.scanning ? '手机与电脑连同一 Wi-Fi 即可自动配对'
                : (this.discovered.length > 0 ? '点击下方设备即可直接无线传包' : '打开电脑端 nx2ohos Studio 后点「重新扫描」'))
                .fontSize(Font.caption)
                .fontColor(TextToken.secondary)
            }
            .layoutWeight(1)
            .alignItems(HorizontalAlign.Start)

            Button(this.scanning ? '扫描中' : '重新扫描')
              .height(36)
              .padding({ left: Space.s4, right: Space.s4 })
              .fontSize(Font.caption)
              .fontWeight(FontWeight.Bold)
              .fontColor('#05070B')
              .backgroundColor('#F8FAFC')
              .borderRadius(Radius.full)
              .enabled(!this.scanning)
              .onClick(() => this.scanLan(true))
          }
          .width('100%')
          .constraintSize({ maxWidth: 680 })
          .padding({ left: Space.s5, right: Space.s5, top: Space.s4, bottom: Space.s4 })
          .backgroundColor('rgba(255,255,255,0.045)')
          .border({ width: 1, color: 'rgba(255,255,255,0.09)', radius: 22 })
          .borderRadius(22)
          .alignItems(VerticalAlign.Center)

          if (this.discovered.length > 0) {
            Column({ space: Space.s2 }) {
              ForEach(this.discovered, (srv: DiscoveredServer) => {
                Row({ space: Space.s3 }) {
                  Circle({ width: 8, height: 8 }).fill(Semantic.success)
                  Column({ space: 2 }) {
                    Text(srv.name)
                      .fontSize(Font.body)
                      .fontWeight(FontWeight.Bold)
                      .fontColor(TextToken.primary)
                    Text(`${srv.packs} 个游戏包 · 同一 Wi-Fi`)
                      .fontSize(Font.caption)
                      .fontColor(TextToken.secondary)
                  }
                  .layoutWeight(1)
                  .alignItems(HorizontalAlign.Start)

                  Button('连接')
                    .height(34)
                    .padding({ left: Space.s5, right: Space.s5 })
                    .fontSize(Font.caption)
                    .fontWeight(FontWeight.Bold)
                    .fontColor('#05070B')
                    .backgroundColor('#F8FAFC')
                    .borderRadius(Radius.full)
                    .onClick(() => this.connectDiscovered(srv))
                }
                .width('100%')
                .constraintSize({ maxWidth: 680 })
                .padding(Space.s4)
                .backgroundColor('rgba(255,255,255,0.04)')
                .border({ width: 1, color: 'rgba(52,211,153,0.36)', radius: 18 })
                .borderRadius(18)
              }, (srv: DiscoveredServer) => srv.url)
            }
          }
        }
        .width('100%')
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
        .alignItems(HorizontalAlign.Center)
      } else {
        // 顶部服务器连接胶囊（隐藏底层 IP/端口，仅展示设备名与自然状态）
        Row({ space: Space.s3 }) {
          Stack({ alignContent: Alignment.Center }) {
            Circle({ width: 22, height: 22 })
              .fill(this.listing ? 'rgba(245,158,11,0.18)'
                : (this.failed ? 'rgba(239,68,68,0.18)' : 'rgba(34,197,94,0.18)'))
            Circle({ width: 9, height: 9 })
              .fill(this.listing ? Semantic.warning : (this.failed ? Semantic.danger : Semantic.success))
          }
          .width(22)
          .height(22)
          Column({ space: 2 }) {
            Text(this.hostName.length > 0 ? `已连接 ${this.hostName}` : '已连接电脑端')
              .fontSize(Font.body)
              .fontWeight(FontWeight.Medium)
              .fontColor(TextToken.primary)
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            Text(this.listing ? '正在拉取游戏清单…'
              : (this.failed ? '连接暂时中断，请检查同一 Wi-Fi' : `同一 Wi-Fi 自动配对 · 共 ${this.rows.length} 个游戏包`))
              .fontSize(Font.caption)
              .fontColor(this.failed ? Semantic.dangerHover : TextToken.secondary)
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
          }
          .layoutWeight(1)
          .alignItems(HorizontalAlign.Start)

          Button(this.scanning ? '扫描中' : '重新扫描')
            .height(34)
            .fontSize(Font.caption)
            .fontColor(TextToken.primary)
            .backgroundColor('rgba(255,255,255,0.07)')
            .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
            .borderRadius(Radius.full)
            .padding({ left: Space.s3, right: Space.s3 })
            .enabled(!this.scanning)
            .onClick(() => this.scanLan(true))

          Button(this.listing ? '刷新中…' : '刷新')
            .height(34)
            .fontSize(Font.caption)
            .fontWeight(FontWeight.Medium)
            .fontColor('#05070B')
            .backgroundColor('#F8FAFC')
            .borderRadius(Radius.full)
            .padding({ left: Space.s4, right: Space.s4 })
            .enabled(!this.listing)
            .onClick(() => { this.refresh(); })
        }
        .width('100%')
        .padding(Space.s4)
        .backgroundColor('rgba(255,255,255,0.045)')
        .borderRadius(20)
        .border({ width: 1, color: 'rgba(255,255,255,0.09)' })

        if (this.discovered.length > 0) {
          Column({ space: Space.s2 }) {
            ForEach(this.discovered, (srv: DiscoveredServer) => {
              Row({ space: Space.s3 }) {
                Circle({ width: 8, height: 8 }).fill(Semantic.success)
                Column({ space: 2 }) {
                  Text(`发现局域网主机：${srv.name}`)
                    .fontSize(Font.caption)
                    .fontWeight(FontWeight.Bold)
                    .fontColor(TextToken.primary)
                  Text(`${srv.packs} 个游戏包 · 同一 Wi-Fi`)
                    .fontSize(Font.micro)
                    .fontColor(TextToken.secondary)
                }
                .layoutWeight(1)
                .alignItems(HorizontalAlign.Start)

                Button(srv.url === this.source ? '当前已连' : '切换连接')
                  .height(30)
                  .padding({ left: Space.s3, right: Space.s3 })
                  .fontSize(Font.micro)
                  .fontWeight(FontWeight.Bold)
                  .fontColor(srv.url === this.source ? TextToken.tertiary : '#05070B')
                  .backgroundColor(srv.url === this.source ? 'rgba(255,255,255,0.06)' : '#F8FAFC')
                  .borderRadius(Radius.full)
                  .enabled(srv.url !== this.source)
                  .onClick(() => this.connectDiscovered(srv))
              }
              .width('100%')
              .padding(Space.s3)
              .backgroundColor('rgba(255,255,255,0.04)')
              .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: 16 })
              .borderRadius(16)
            }, (srv: DiscoveredServer) => srv.url)
          }
          .width('100%')
        }

        if (this.rows.length === 0 && !this.listing) {
          Column({ space: Space.s2 }) {
            Text(this.status.length ? this.status : '暂无可下载数据包')
              .fontSize(Font.body)
              .fontColor(this.failed ? Semantic.dangerHover : TextToken.secondary)
          }
          .width('100%')
          .layoutWeight(1)
          .justifyContent(FlexAlign.Center)
        } else {
          List({ space: Space.s3 }) {
            ForEach(this.rows, (r: PackProgress) => {
              ListItem() {
                Column({ space: Space.s2 }) {
                  Row({ space: Space.s3 }) {
                    Column({ space: 3 }) {
                      Text(this.friendlyName(r))
                        .fontSize(Font.body)
                        .fontWeight(FontWeight.Medium)
                        .fontColor(TextToken.primary)
                        .maxLines(1)
                        .textOverflow({ overflow: TextOverflow.Ellipsis })
                      Text(r.state === PackState.Failed
                        ? ('失败：' + r.note)
                        : sizeLabel(r.pack.bytes))
                        .fontSize(Font.caption)
                        .fontColor(r.state === PackState.Failed ? Semantic.dangerHover : TextToken.tertiary)
                        .maxLines(1)
                        .textOverflow({ overflow: TextOverflow.Ellipsis })
                    }
                    .layoutWeight(1)
                    .alignItems(HorizontalAlign.Start)

                    if (r.state === PackState.Downloading) {
                      Button(r.total > 0 ? (`暂停 ${Math.floor(r.got * 100 / r.total)}%`) : '暂停')
                        .height(36)
                        .fontSize(Font.caption)
                        .fontColor('#FCD34D')
                        .backgroundColor('rgba(245,158,11,0.14)')
                        .border({ width: 1, color: 'rgba(245,158,11,0.34)', radius: Radius.full })
                        .borderRadius(Radius.full)
                        .padding({ left: Space.s4, right: Space.s4 })
                        .onClick(() => { RemoteDownloads.cancel(r.pack.title); })
                    } else if (r.state === PackState.Importing) {
                      Text('正在解包导入…')
                        .fontSize(Font.label)
                        .fontColor(TextToken.secondary)
                    } else if (r.state === PackState.Installed) {
                      Text('✓ 已安装')
                        .fontSize(Font.label)
                        .fontWeight(FontWeight.Medium)
                        .fontColor(Semantic.success)
                        .padding({ left: Space.s3, right: Space.s3, top: 6, bottom: 6 })
                        .backgroundColor('rgba(16,185,129,0.14)')
                        .border({ width: 1, color: 'rgba(52,211,153,0.32)', radius: Radius.full })
                        .borderRadius(Radius.full)
                    } else {
                      Button(r.state === PackState.Failed ? '重试' : '下载')
                        .height(36)
                        .fontSize(Font.label - 1)
                        .fontWeight(FontWeight.Bold)
                        .fontColor(r.state === PackState.Failed ? '#FFE4E6' : '#05070B')
                        .backgroundColor(r.state === PackState.Failed ? 'rgba(244,63,94,0.28)' : '#F8FAFC')
                        .border({
                          width: 1,
                          color: r.state === PackState.Failed ? 'rgba(251,113,133,0.44)' : '#FFFFFF',
                          radius: Radius.full
                        })
                        .borderRadius(Radius.full)
                        .padding({ left: Space.s5, right: Space.s5 })
                        .onClick(() => { this.download(r.pack.title); })
                    }
                  }
                  .width('100%')

                  if (r.state === PackState.Downloading) {
                    Progress({ value: r.total > 0 ? r.got : 0, total: r.total > 0 ? r.total : 1, type: ProgressType.Linear })
                      .width('100%')
                      .height(4)
                      .color('#F8FAFC')
                      .backgroundColor('rgba(255,255,255,0.12)')
                    Row() {
                      Text(`${sizeLabel(r.got)} / ${sizeLabel(r.total > 0 ? r.total : r.pack.bytes)}`)
                        .fontSize(Font.caption)
                        .fontColor(TextToken.secondary)
                      Blank()
                      Text(this.paceLabel(r))
                        .fontSize(Font.caption)
                        .fontColor(TextToken.primary)
                    }
                    .width('100%')
                  }
                }
                .width('100%')
                .padding(Space.s4)
                .backgroundColor('rgba(255,255,255,0.045)')
                .borderRadius(20)
                .border({ width: 1, color: 'rgba(255,255,255,0.09)' })
              }
            }, (r: PackProgress) => `${r.pack.title}:${r.state}:${r.got}`)
          }
          .width('100%')
          .layoutWeight(1)
          .scrollBar(BarState.Auto)
        }
      }
    }
    .width('100%')
    .layoutWeight(1)
    .padding({ left: Space.s5, right: Space.s5, top: Space.s2, bottom: Space.s4 })
  }
}
