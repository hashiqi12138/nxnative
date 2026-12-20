/*
 * OnboardingWizard.ets - First-launch 3-step interactive onboarding guide (Obsidian Console Glass).
 * Walks new users through single-host architecture, PC Studio packaging/distribution, and LAN auto-discovery.
 */

import { Bg, Surface, Text as TextToken, Semantic, Space, Font, Radius, Z } from '../theme/Tokens';

@Component
export struct OnboardingWizard {
  @Prop visible: boolean = false;
  @State step: number = 0;

  onFinish: (goDownloads: boolean) => void = (_go: boolean) => {};

  private stepTitle(): string {
    if (this.step === 0) return '欢迎使用 nx2ohos';
    if (this.step === 1) return '电脑端一键打包与分发';
    return '同 Wi-Fi 自动发现导入';
  }

  private stepSubtitle(): string {
    if (this.step === 0) {
      return '通用原生执行引擎已安装完成。采用单宿主架构，只需导入游戏包（.nxpk）即可直接游玩，后续增删游戏无需重装应用。';
    }
    if (this.step === 1) {
      return '在电脑上双击打开免安装 nx2ohos-Studio.exe（无需安装 Python 或 DevEco），软件启动即自动开启无线分发服务。';
    }
    return '确保手机与电脑连接同一个 Wi-Fi，进入顶部「下载库」会自动扫描并直连电脑主机，无需手动输入 IP。';
  }

  private bullet1(): string {
    if (this.step === 0) return '• 零 CPU 模拟：Switch 1 / Switch 2 原生 ARM64 执行';
    if (this.step === 1) return '• 已有 .nxpk：在「无线分发」点击「+ 添加游戏」或指定单个游戏';
    return '• 自动发现：通过 UDP 28898 识别同网段电脑，点击即可下载';
  }

  private bullet2(): string {
    if (this.step === 0) return '• 多游戏隔离：存档按游戏自动独立保存，互不覆盖';
    if (this.step === 1) return '• 原始镜像：在「一键打包」拖入游戏目录即可生成 .nxpk';
    return '• 断点续传：大文件传输中断后可从断点继续，支持增量更新';
  }

  private bullet3(): string {
    if (this.step === 0) return '• 局内调优：游戏内点顶部「菜单」可调画面比例、FPS 浮窗与手柄';
    if (this.step === 1) return '• 无需重装 HAP：PC 端只负责游戏打包与分发，轻量高效';
    return '• 若未扫描到，请检查 Windows 防火墙是否放行专用网络';
  }

  build() {
    if (this.visible) {
      Stack({ alignContent: Alignment.Center }) {
        Column()
          .width('100%')
          .height('100%')
          .backgroundColor('rgba(4,7,14,0.82)')

        Column({ space: Space.s4 }) {
          // Top step indicator & Skip
          Row() {
            Text(`新手引导 · 第 ${this.step + 1} / 3 步`)
              .fontSize(Font.caption)
              .fontWeight(FontWeight.Bold)
              .fontColor(Semantic.accent)
              .padding({ left: 10, right: 10, top: 4, bottom: 4 })
              .backgroundColor(Semantic.accentSoft)
              .border({ width: 1, color: Semantic.accent, radius: Radius.full })
              .borderRadius(Radius.full)
            Blank()
            Button('跳过')
              .height(28)
              .fontSize(Font.caption)
              .fontColor(TextToken.tertiary)
              .backgroundColor(Color.Transparent)
              .onClick(() => {
                this.step = 0;
                this.onFinish(false);
              })
          }
          .width('100%')

          // Step progress pills
          Row({ space: 6 }) {
            Column()
              .width(this.step === 0 ? 28 : 8)
              .height(6)
              .borderRadius(Radius.full)
              .backgroundColor(this.step >= 0 ? Semantic.accent : Semantic.track)
            Column()
              .width(this.step === 1 ? 28 : 8)
              .height(6)
              .borderRadius(Radius.full)
              .backgroundColor(this.step >= 1 ? Semantic.accent : Semantic.track)
            Column()
              .width(this.step === 2 ? 28 : 8)
              .height(6)
              .borderRadius(Radius.full)
              .backgroundColor(this.step >= 2 ? Semantic.accent : Semantic.track)
          }
          .width('100%')

          // Title & description
          Column({ space: Space.s2 }) {
            Text(this.stepTitle())
              .fontSize(22)
              .fontWeight(FontWeight.Bold)
              .fontColor(TextToken.primary)
              .width('100%')
            Text(this.stepSubtitle())
              .fontSize(Font.body)
              .fontColor(TextToken.secondary)
              .lineHeight(22)
              .width('100%')
          }
          .width('100%')

          // Structured highlights card
          Column({ space: Space.s2 }) {
            Text(this.bullet1())
              .fontSize(Font.caption)
              .fontColor(TextToken.primary)
              .width('100%')
            Text(this.bullet2())
              .fontSize(Font.caption)
              .fontColor(TextToken.primary)
              .width('100%')
            Text(this.bullet3())
              .fontSize(Font.caption)
              .fontColor(TextToken.secondary)
              .width('100%')
          }
          .width('100%')
          .padding(Space.s4)
          .backgroundColor(Bg.card)
          .border({ width: 1, color: Surface.hairlineSoft, radius: Radius.lg })
          .borderRadius(Radius.lg)

          // Navigation buttons
          Row({ space: Space.s3 }) {
            if (this.step > 0) {
              Button('上一步')
                .height(40)
                .padding({ left: Space.s5, right: Space.s5 })
                .fontSize(Font.label)
                .fontColor(TextToken.primary)
                .backgroundColor(Bg.elevated)
                .border({ width: 1, color: Surface.hairlineTop, radius: Radius.full })
                .borderRadius(Radius.full)
                .onClick(() => { this.step = Math.max(0, this.step - 1); })
            }
            Blank()
            if (this.step < 2) {
              Button('下一步')
                .height(40)
                .padding({ left: Space.s6, right: Space.s6 })
                .fontSize(Font.label)
                .fontWeight(FontWeight.Bold)
                .fontColor(TextToken.inverse)
                .backgroundColor(Semantic.accent)
                .borderRadius(Radius.full)
                .onClick(() => { this.step = Math.min(2, this.step + 1); })
            } else {
              Button('前往下载库')
                .height(40)
                .padding({ left: Space.s6, right: Space.s6 })
                .fontSize(Font.label)
                .fontWeight(FontWeight.Bold)
                .fontColor(TextToken.inverse)
                .backgroundColor(Semantic.accent)
                .borderRadius(Radius.full)
                .onClick(() => {
                  this.step = 0;
                  this.onFinish(true);
                })
            }
          }
          .width('100%')
          .margin({ top: Space.s2 })
        }
        .width('86%')
        .constraintSize({ maxWidth: 540 })
        .padding(Space.s6)
        .backgroundColor(Bg.drawerGlass)
        .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
        .border({ width: 1, color: Surface.hairlineTop, radius: Radius.lg })
        .borderRadius(Radius.lg)
      }
      .width('100%')
      .height('100%')
      .zIndex(Z.toast)
    }
  }
}
