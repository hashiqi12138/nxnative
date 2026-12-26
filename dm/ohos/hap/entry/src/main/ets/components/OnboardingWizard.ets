/*
 * OnboardingWizard.ets — Minimalist 3-step animated onboarding guide matching v3 prototype.
 */

import { Surface, Text as TextToken, Semantic, Space, Font, Radius, Z } from '../theme/Tokens';

@Component
export struct OnboardingWizard {
  @Prop visible: boolean = false;
  @State step: number = 0;
  @State private pulse: boolean = false;
  private pulseTimer: number = -1;

  onFinish: (goDownloads: boolean) => void = (_go: boolean) => {};

  aboutToAppear(): void {
    this.pulseTimer = setInterval(() => {
      this.pulse = !this.pulse;
    }, 950);
  }

  aboutToDisappear(): void {
    if (this.pulseTimer >= 0) {
      clearInterval(this.pulseTimer);
      this.pulseTimer = -1;
    }
  }

  private stepTitle(): string {
    if (this.step === 0) return '自动发现你的电脑';
    if (this.step === 1) return '游戏包无感直传';
    return '手柄直连 · 静默更新';
  }

  private stepSubtitle(): string {
    if (this.step === 0) {
      return '手机与电脑连接同一 Wi-Fi，打开 PC 端 Studio 即可自动配对，无需输 IP、无需数据线。';
    }
    if (this.step === 1) {
      return '电脑拖入游戏一键打包为 .nxpk，手机点击即可断点续传，并原生呈现 1:1 图标融入桌面。';
    }
    return '蓝牙手柄即插即用，方向键丝滑切换焦点；右上角极简圆点提醒新版本，绝不打断游戏体验。';
  }

  @Builder
  stepVisual() {
    Stack({ alignContent: Alignment.Center }) {
      Column()
        .width('100%')
        .height('100%')
        .radialGradient({
          center: ['50%', '50%'],
          radius: '70%',
          colors: [['rgba(56,189,248,0.14)', 0.0], ['rgba(0,0,0,0.22)', 1.0]]
        })

      if (this.step === 0) {
        Row({ space: 28 }) {
          Stack({ alignContent: Alignment.Center }) {
            Text('PC')
              .fontSize(13)
              .fontWeight(FontWeight.Bold)
              .fontColor(TextToken.primary)
          }
          .width(54)
          .height(54)
          .borderRadius(16)
          .backgroundColor('rgba(255,255,255,0.08)')
          .border({ width: 1, color: 'rgba(255,255,255,0.18)', radius: 16 })

          Row() {
            Circle({ width: 8, height: 8 })
              .fill(Semantic.success)
              .shadow({ radius: 12, color: Semantic.success, offsetX: 0, offsetY: 0 })
              .translate({ x: this.pulse ? 26 : -26 })
              .animation({ duration: 900, curve: Curve.EaseInOut })
          }
          .width(68)
          .height(2)
          .backgroundColor('rgba(255,255,255,0.16)')
          .justifyContent(FlexAlign.Center)

          Stack({ alignContent: Alignment.Center }) {
            Image($r('app.media.startIcon'))
              .width(34)
              .height(34)
              .borderRadius(9)
          }
          .width(54)
          .height(54)
          .borderRadius(16)
          .backgroundColor('rgba(255,255,255,0.08)')
          .border({ width: 1, color: 'rgba(255,255,255,0.18)', radius: 16 })
        }
        .alignItems(VerticalAlign.Center)
      } else if (this.step === 1) {
        Stack({ alignContent: Alignment.Center }) {
          Column()
            .width(180)
            .height(2)
            .backgroundColor('rgba(255,255,255,0.14)')
          Stack({ alignContent: Alignment.Center }) {
            Text('.nxpk')
              .fontSize(10)
              .fontWeight(FontWeight.Bold)
              .fontColor('#E0F2FE')
          }
          .width(50)
          .height(50)
          .borderRadius(12)
          .backgroundColor('rgba(56,189,248,0.22)')
          .border({ width: 1.5, color: 'rgba(125,211,252,0.7)', radius: 12 })
          .shadow({ radius: 20, color: 'rgba(56,189,248,0.42)', offsetX: 0, offsetY: 0 })
          .translate({ x: this.pulse ? 58 : -58 })
          .animation({ duration: 920, curve: Curve.FastOutSlowIn })
        }
        .width('100%')
        .height('100%')
      } else {
        Row({ space: 14 }) {
          Column()
            .width(44)
            .height(44)
            .borderRadius(11)
            .backgroundColor(this.pulse ? 'rgba(56,189,248,0.22)' : 'rgba(255,255,255,0.07)')
            .border({ width: 1.5, color: this.pulse ? '#FFFFFF' : 'rgba(255,255,255,0.12)', radius: 11 })
            .scale({ x: this.pulse ? 1.14 : 1, y: this.pulse ? 1.14 : 1 })
            .animation({ duration: 480, curve: Curve.FastOutSlowIn })
          Column()
            .width(44)
            .height(44)
            .borderRadius(11)
            .backgroundColor(!this.pulse ? 'rgba(56,189,248,0.22)' : 'rgba(255,255,255,0.07)')
            .border({ width: 1.5, color: !this.pulse ? '#FFFFFF' : 'rgba(255,255,255,0.12)', radius: 11 })
            .scale({ x: !this.pulse ? 1.14 : 1, y: !this.pulse ? 1.14 : 1 })
            .animation({ duration: 480, curve: Curve.FastOutSlowIn })
          Column()
            .width(44)
            .height(44)
            .borderRadius(11)
            .backgroundColor('rgba(255,255,255,0.07)')
            .border({ width: 1.5, color: 'rgba(255,255,255,0.12)', radius: 11 })
        }
        .alignItems(VerticalAlign.Center)
      }
    }
    .width('100%')
    .height(126)
    .borderRadius(18)
    .clip(true)
    .border({ width: 1, color: 'rgba(255,255,255,0.07)', radius: 18 })
  }

  build() {
    if (this.visible) {
      Stack({ alignContent: Alignment.Center }) {
        Column()
          .width('100%')
          .height('100%')
          .backgroundColor('rgba(4,6,12,0.78)')
          .onClick(() => {
            this.step = 0;
            this.onFinish(false);
          })

        Column({ space: Space.s4 }) {
          this.stepVisual()

          Column({ space: 8 }) {
            Text(this.stepTitle())
              .fontSize(20)
              .fontWeight(FontWeight.Bold)
              .fontColor('#FFFFFF')
              .textAlign(TextAlign.Center)
              .width('100%')
            Text(this.stepSubtitle())
              .fontSize(Font.caption + 1)
              .fontColor(TextToken.secondary)
              .lineHeight(20)
              .textAlign(TextAlign.Center)
              .width('100%')
          }
          .width('100%')
          .padding({ left: Space.s2, right: Space.s2 })

          // Animated progress dots
          Row({ space: 7 }) {
            Column()
              .width(this.step === 0 ? 24 : 7)
              .height(7)
              .borderRadius(Radius.full)
              .backgroundColor(this.step === 0 ? '#FFFFFF' : 'rgba(255,255,255,0.22)')
              .animation({ duration: 280, curve: Curve.FastOutSlowIn })
            Column()
              .width(this.step === 1 ? 24 : 7)
              .height(7)
              .borderRadius(Radius.full)
              .backgroundColor(this.step === 1 ? '#FFFFFF' : 'rgba(255,255,255,0.22)')
              .animation({ duration: 280, curve: Curve.FastOutSlowIn })
            Column()
              .width(this.step === 2 ? 24 : 7)
              .height(7)
              .borderRadius(Radius.full)
              .backgroundColor(this.step === 2 ? '#FFFFFF' : 'rgba(255,255,255,0.22)')
              .animation({ duration: 280, curve: Curve.FastOutSlowIn })
          }
          .width('100%')
          .justifyContent(FlexAlign.Center)

          Row() {
            Button('跳过')
              .height(38)
              .fontSize(Font.caption + 1)
              .fontColor(TextToken.tertiary)
              .backgroundColor(Color.Transparent)
              .onClick(() => {
                this.step = 0;
                this.onFinish(false);
              })
            Blank()
            Button(this.step < 2 ? '下一步' : '开始体验')
              .height(38)
              .padding({ left: Space.s6, right: Space.s6 })
              .fontSize(Font.caption + 1)
              .fontWeight(FontWeight.Bold)
              .fontColor('#05070B')
              .backgroundColor('#F8FAFC')
              .borderRadius(Radius.full)
              .onClick(() => {
                if (this.step < 2) {
                  this.step = this.step + 1;
                } else {
                  this.step = 0;
                  this.onFinish(false);
                }
              })
          }
          .width('100%')
        }
        .width('86%')
        .constraintSize({ maxWidth: 480 })
        .padding(Space.s5)
        .linearGradient({
          angle: 160,
          colors: [['rgba(24,30,44,0.94)', 0.0], ['rgba(11,14,22,0.96)', 1.0]]
        })
        .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
        .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: 24 })
        .borderRadius(24)
        .shadow({ radius: 48, color: 'rgba(0,0,0,0.72)', offsetX: 0, offsetY: 16 })
      }
      .width('100%')
      .height('100%')
      .zIndex(Z.toast)
    }
  }
}
