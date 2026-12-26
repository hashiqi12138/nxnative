/*
 * DiagHud.ets — Prototype-matched real-time telemetry HUD pill (nx2ohos_prototype.html .launch-hud).
 *
 * Modes:
 *   0 = Off
 *   1 = Compact ("● 60 fps | 17 ms" — exact prototype capsule styling)
 *   2 = Pro Debug Overlay (FPS / 10s avg / ms, Frame#, Shaders hit/miss, Draws, RSS MB, [RED] badge)
 */

import { Text as TextToken, Semantic, Radius } from '../theme/Tokens';
import { DiagStats, readDiagStats } from '../common/DiagReport';

@Component
export struct DiagHud {
  @Prop visible: boolean = true;
  @Prop mode: number = 1;
  /** Default false = top-left (matching prototype); flips cleanly to top-right when user prefers. */
  @Prop rightCorner: boolean = false;
  onCycleMode: () => void = () => {};
  onOpenLogs: () => void = () => {};

  @State stats: DiagStats = {
    fpsNow: 0, fpsAvgMs: 0, fpsAvg10: 0, frame: 0,
    shaderHit: 0, shaderMiss: 0, draws: 0, skipProg: 0, skipRt: 0, skipPipe: 0,
    passes: 0, pipesBuilt: 0, rssMb: 0, vszMb: 0, redCount: 0, logCount: 0
  };
  private timer: number = -1;

  aboutToAppear(): void {
    this.poll();
    this.timer = setInterval(() => {
      if (this.visible && this.mode > 0) this.poll();
    }, 500);
  }

  aboutToDisappear(): void {
    if (this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
  }

  private poll(): void {
    this.stats = readDiagStats();
  }

  private dotColor(): string {
    if (this.stats.fpsNow >= 50) return Semantic.success;
    if (this.stats.fpsNow >= 25) return Semantic.warning;
    return '#FB7185';
  }

  build() {
    if (this.visible && this.mode > 0) {
      if (this.mode === 1) {
        Row({ space: 8 }) {
          Circle({ width: 6, height: 6 })
            .fill(this.dotColor())
            .shadow({ radius: 6, color: this.dotColor(), offsetX: 0, offsetY: 0 })
          Text(`${this.stats.fpsNow} FPS`)
            .fontSize(11)
            .fontWeight(FontWeight.Medium)
            .fontColor('#FFFFFF')
          Text('|')
            .fontSize(10)
            .fontColor('rgba(255,255,255,0.28)')
          Text(`${this.stats.fpsAvgMs} ms`)
            .fontSize(11)
            .fontColor('#7DD3FC')
        }
        .height(26)
        .padding({ left: 12, right: 12 })
        .backgroundColor('rgba(6,9,16,0.72)')
        .backgroundBlurStyle(BlurStyle.Thin, { colorMode: ThemeColorMode.DARK })
        .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
        .borderRadius(Radius.full)
        .alignItems(VerticalAlign.Center)
        .position(this.rightCorner ? { right: 18, top: 6 } : { left: 18, top: 6 })
        .onClick(() => this.onCycleMode())
      } else {
        Column({ space: 3 }) {
          Row({ space: 8 }) {
            Circle({ width: 6, height: 6 })
              .fill(this.dotColor())
            Text(`${this.stats.fpsNow} FPS (10s ${this.stats.fpsAvg10})`)
              .fontSize(11)
              .fontWeight(FontWeight.Bold)
              .fontColor('#FFFFFF')
            Text(`${this.stats.fpsAvgMs} ms`)
              .fontSize(10.5)
              .fontColor('#7DD3FC')
            if (this.stats.redCount > 0) {
              Text(`RED ${this.stats.redCount}`)
                .fontSize(9.5)
                .fontWeight(FontWeight.Bold)
                .fontColor('#FFE4E6')
                .backgroundColor('rgba(244,63,94,0.34)')
                .border({ width: 1, color: 'rgba(251,113,133,0.48)', radius: Radius.full })
                .borderRadius(Radius.full)
                .padding({ left: 6, right: 6, top: 1, bottom: 1 })
                .onClick(() => this.onOpenLogs())
            }
          }
          .alignItems(VerticalAlign.Center)
          Text(`F#${this.stats.frame} · SH ${this.stats.shaderHit}/${this.stats.shaderHit + this.stats.shaderMiss} (miss ${this.stats.shaderMiss})`)
            .fontSize(10)
            .fontColor(TextToken.secondary)
          Text(`Draw ${this.stats.draws} (skip ${this.stats.skipProg + this.stats.skipPipe}) · RSS ${this.stats.rssMb} MB`)
            .fontSize(10)
            .fontColor(TextToken.tertiary)
        }
        .alignItems(HorizontalAlign.Start)
        .padding({ left: 12, right: 12, top: 7, bottom: 7 })
        .backgroundColor('rgba(6,9,16,0.82)')
        .backgroundBlurStyle(BlurStyle.Thin, { colorMode: ThemeColorMode.DARK })
        .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: 14 })
        .borderRadius(14)
        .position(this.rightCorner ? { right: 18, top: 6 } : { left: 18, top: 6 })
        .onClick(() => this.onCycleMode())
      }
    }
  }
}
