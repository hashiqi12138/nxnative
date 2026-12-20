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
        Column({ space: Space.s4 }) {
          Text(this.scanning ? '正在自动发现电脑端…' : (this.discovered.length > 0 ? '已发现电脑端 nx2ohos Studio' : '未找到电脑端 nx2ohos Studio'))
            .fontSize(Font.title)
            .fontWeight(FontWeight.Bold)
            .fontColor(TextToken.primary)
          Text(this.status.length > 0 ? this.status : '确保手机与电脑在同一 Wi-Fi 下，并在电脑端开启「局域网分发」即可自动发现。')
            .fontSize(Font.body)
            .fontColor(TextToken.secondary)
            .textAlign(TextAlign.Center)
            .constraintSize({ maxWidth: 480 })
          if (this.discovered.length === 0) {
            Column({ space: Space.s2 }) {
              Text('三步无线导入引导')
                .fontSize(Font.caption)
                .fontWeight(FontWeight.Bold)
                .fontColor(Semantic.accent)
                .width('100%')
              Text('1. 在电脑打开 nx2ohos Studio（启动即自动开启无线分发）')
                .fontSize(Font.caption)
                .fontColor(TextToken.secondary)
                .width('100%')
              Text('2. 在电脑端「无线分发」添加 .nxpk 游戏包，或打包生成新游戏')
                .fontSize(Font.caption)
                .fontColor(TextToken.secondary)
                .width('100%')
              Text('3. 手机与电脑连接同一 Wi-Fi，点击下方「重新扫描」即可自动发现并下载')
                .fontSize(Font.caption)
                .fontColor(TextToken.secondary)
                .width('100%')
            }
            .width('100%')
            .constraintSize({ maxWidth: 480 })
            .padding(Space.s4)
            .backgroundColor(Bg.card)
            .border({ width: 1, color: Semantic.borderSubtle, radius: Radius.lg })
            .borderRadius(Radius.lg)
          }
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
                    Text(`${srv.ip}:${srv.port} · ${srv.packs} 个游戏包`)
                      .fontSize(Font.caption)
                      .fontColor(TextToken.secondary)
                  }
                  .layoutWeight(1)
                  .alignItems(HorizontalAlign.Start)

                  Button('立即直连')
                    .height(34)
                    .padding({ left: Space.s4, right: Space.s4 })
                    .fontSize(Font.caption)
                    .fontWeight(FontWeight.Bold)
                    .fontColor(TextToken.inverse)
                    .backgroundColor(Semantic.accent)
                    .borderRadius(Radius.full)
                    .onClick(() => this.connectDiscovered(srv))
                }
                .width('100%')
                .constraintSize({ maxWidth: 460 })
                .padding(Space.s3)
                .backgroundColor(Bg.card)
                .border({ width: 1, color: Semantic.accent, radius: Radius.lg })
                .borderRadius(Radius.lg)
              }, (srv: DiscoveredServer) => srv.url)
            }
          }
          Row({ space: Space.s3 }) {
            Button(this.scanning ? '正在扫描…' : '重新扫描')
              .height(Size.buttonMd)
              .padding({ left: Space.s6, right: Space.s6 })
              .fontSize(Font.label)
              .fontWeight(FontWeight.Medium)
              .fontColor(TextToken.inverse)
              .backgroundColor(Semantic.accent)
              .borderRadius(Radius.full)
              .enabled(!this.scanning)
              .onClick(() => this.scanLan(true))
          }
        }
        .width('100%')
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
      } else {
        // 顶部服务器连接胶囊
        Row({ space: Space.s3 }) {
          Circle({ width: 9, height: 9 })
            .fill(this.listing ? Semantic.warning : (this.failed ? Semantic.danger : Semantic.success))
          Column({ space: 2 }) {
            Text(this.hostName.length > 0 ? `${this.hostName} (${this.source.replace(/^https?:\/\//, '')})` : this.source.replace(/^https?:\/\//, ''))
              .fontSize(Font.body)
              .fontWeight(FontWeight.Medium)
              .fontColor(TextToken.primary)
              .maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis })
            Text(this.listing ? '正在拉取游戏清单…'
              : (this.failed ? this.status : `自动发现已连接 · 共 ${this.rows.length} 个游戏包`))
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
            .fontColor(Semantic.accent)
            .backgroundColor(Bg.elevated)
            .border({ width: 1, color: Semantic.accent, radius: Radius.full })
            .borderRadius(Radius.full)
            .padding({ left: Space.s3, right: Space.s3 })
            .enabled(!this.scanning)
            .onClick(() => this.scanLan(true))

          Button(this.listing ? '刷新中…' : '刷新清单')
            .height(34)
            .fontSize(Font.caption)
            .fontWeight(FontWeight.Medium)
            .fontColor(TextToken.inverse)
            .backgroundColor(Semantic.accent)
            .borderRadius(Radius.full)
            .padding({ left: Space.s4, right: Space.s4 })
            .enabled(!this.listing)
            .onClick(() => { this.refresh(); })
        }
        .width('100%')
        .padding(Space.s4)
        .backgroundColor(Bg.card)
        .borderRadius(Radius.lg)
        .border({ width: 1, color: Semantic.borderSubtle })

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
                  Text(`${srv.ip}:${srv.port} · ${srv.packs} 个游戏包`)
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
                  .fontColor(TextToken.inverse)
                  .backgroundColor(Semantic.accent)
                  .borderRadius(Radius.full)
                  .enabled(srv.url !== this.source)
                  .onClick(() => this.connectDiscovered(srv))
              }
              .width('100%')
              .padding(Space.s3)
              .backgroundColor(Bg.elevated)
              .border({ width: 1, color: Semantic.accent, radius: Radius.md })
              .borderRadius(Radius.md)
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
                        : `${r.pack.name} · ${r.pack.title} · ${sizeLabel(r.pack.bytes)}`)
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
                        .fontColor(Semantic.warning)
                        .backgroundColor(Semantic.warningSoft)
                        .borderRadius(Radius.full)
                        .padding({ left: Space.s4, right: Space.s4 })
                        .onClick(() => { RemoteDownloads.cancel(r.pack.title); })
                    } else if (r.state === PackState.Importing) {
                      Text('正在解包导入…')
                        .fontSize(Font.label)
                        .fontColor(Semantic.accent)
                    } else if (r.state === PackState.Installed) {
                      Text('✓ 已安装')
                        .fontSize(Font.label)
                        .fontWeight(FontWeight.Medium)
                        .fontColor(Semantic.success)
                        .padding({ left: Space.s3, right: Space.s3, top: 6, bottom: 6 })
                        .backgroundColor(Semantic.successSoft)
                        .borderRadius(Radius.full)
                    } else {
                      Button(r.state === PackState.Failed ? '重试' : '下载')
                        .height(36)
                        .fontSize(Font.label)
                        .fontWeight(FontWeight.Medium)
                        .fontColor(TextToken.inverse)
                        .backgroundColor(r.state === PackState.Failed ? Semantic.coral : Semantic.accent)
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
                      .color(Semantic.accent)
                      .backgroundColor(Semantic.track)
                    Row() {
                      Text(`${sizeLabel(r.got)} / ${sizeLabel(r.total > 0 ? r.total : r.pack.bytes)}`)
                        .fontSize(Font.caption)
                        .fontColor(TextToken.secondary)
                      Blank()
                      Text(this.paceLabel(r))
                        .fontSize(Font.caption)
                        .fontColor(Semantic.accent)
                    }
                    .width('100%')
                  }
                }
                .width('100%')
                .padding(Space.s4)
                .backgroundColor(Bg.card)
                .borderRadius(Radius.md)
                .border({ width: 1, color: Semantic.borderSubtle })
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
