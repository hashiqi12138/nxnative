/*
 * DiagHud.ets — 3-mode real-time telemetry HUD overlay for gameplay (P1).
 *
 * Modes:
 *   0 = Off
 *   1 = Compact ("60 fps · 16.6 ms")
 *   2 = Pro Debug Overlay (FPS / 10s avg / ms, Frame#, Shaders hit/total + miss, Draws/Skips, RSS MB, [RED] count)
 *
 * Tap pill to cycle mode; in Pro mode, tapping the [RED] badge invokes onOpenLogs.
 */

import { Text as TextToken, Semantic, Radius } from '../theme/Tokens';
import { DiagStats, readDiagStats } from '../common/DiagReport';

@Component
export struct DiagHud {
  @Prop visible: boolean = true;
  @Prop mode: number = 1;
  @Prop rightCorner: boolean = true;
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

  build() {
    if (this.visible && this.mode > 0) {
      if (this.mode === 1) {
        Text(`${this.stats.fpsNow} fps · ${this.stats.fpsAvgMs} ms`)
          .fontSize(12)
          .fontColor(this.stats.fpsNow >= 25 ? Semantic.success : Semantic.warning)
          .padding({ left: 10, right: 10, top: 4, bottom: 4 })
          .backgroundColor('rgba(11,15,23,0.74)')
          .border({ width: 1, color: Semantic.borderSubtle, radius: Radius.full })
          .borderRadius(Radius.full)
          .position(this.rightCorner ? { x: '82%', y: 10 } : { x: 14, y: 10 })
          .onClick(() => this.onCycleMode())
      } else {
        Column({ space: 3 }) {
          Row({ space: 8 }) {
            Text(`${this.stats.fpsNow} fps (10s ${this.stats.fpsAvg10}) · ${this.stats.fpsAvgMs} ms`)
              .fontSize(11)
              .fontWeight(FontWeight.Bold)
              .fontColor(this.stats.fpsNow >= 25 ? Semantic.success : Semantic.warning)
            if (this.stats.redCount > 0) {
              Text(`RED ${this.stats.redCount}`)
                .fontSize(10)
                .fontWeight(FontWeight.Bold)
                .fontColor('#FFFFFF')
                .backgroundColor(Semantic.danger)
                .borderRadius(Radius.sm)
                .padding({ left: 5, right: 5, top: 1, bottom: 1 })
                .onClick(() => this.onOpenLogs())
            }
          }
          Text(`F#${this.stats.frame} · SH ${this.stats.shaderHit}/${this.stats.shaderHit + this.stats.shaderMiss} (miss ${this.stats.shaderMiss})`)
            .fontSize(10)
            .fontColor(TextToken.secondary)
          Text(`Draw ${this.stats.draws} (skip ${this.stats.skipProg + this.stats.skipPipe}) · RSS ${this.stats.rssMb} MB`)
            .fontSize(10)
            .fontColor(TextToken.tertiary)
        }
        .alignItems(HorizontalAlign.Start)
        .padding({ left: 10, right: 10, top: 6, bottom: 6 })
        .backgroundColor('rgba(8,12,20,0.84)')
        .border({ width: 1, color: Semantic.borderSubtle, radius: Radius.md })
        .borderRadius(Radius.md)
        .position(this.rightCorner ? { x: '68%', y: 10 } : { x: 14, y: 10 })
        .onClick(() => this.onCycleMode())
      }
    }
  }
}
