/*
 * ReportSheet.ets — in-game / library 1-tap diagnostic report modal (P0/P1/P2).
 *
 * Lets the player pick a symptom category, type an optional description, toggle save/shaders/frames,
 * generate a self-contained .nxreport.zip, export via DocumentViewPicker, upload to LAN/relay to get
 * a short D-XXXX diagnostic code, or copy a pre-filled GitHub Issue template to clipboard.
 */

import { common } from '@kit.AbilityKit';
import { promptAction } from '@kit.ArkUI';
import { Bg, Text as TextToken, Semantic, Space, Font, Radius, Z } from '../theme/Tokens';
import {
  createDiagnosticBundle,
  exportReportWithPicker,
  uploadReportBundle,
  formatIssueTemplate,
  copyToClipboard,
  ReportResult,
  UploadResult
} from '../common/DiagReport';

const SYMPTOMS: string[] = ['闪退/崩溃', '黑屏/无画面', '花屏/着色器', '卡顿/掉帧', '无声/破音', '操控/其他'];

@Component
export struct ReportSheet {
  @Prop @Watch('onVisibleChange') visible: boolean = false;
  @Prop titleId: string = '';
  @Prop gameName: string = '';
  @Prop inGame: boolean = true;
  onClose: () => void = () => {};

  @State category: string = '花屏/着色器';
  @State note: string = '';
  @State includeSave: boolean = true;
  @State includeShaders: boolean = true;
  @State includeFrames: boolean = true;
  @State busy: boolean = false;
  @State statusMsg: string = '';
  @State lastZipPath: string = '';
  @State diagCode: string = '';

  private onVisibleChange(): void {
    if (this.visible) {
      this.lastZipPath = '';
      this.diagCode = '';
      this.statusMsg = '';
    }
  }

  private async ensureBundle(): Promise<ReportResult | null> {
    const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
    if (!ctx) return null;
    this.busy = true;
    this.statusMsg = '正在打包诊断信息（日志/配置/存档）…';
    const res: ReportResult = await createDiagnosticBundle(ctx, {
      titleId: this.titleId,
      gameName: this.gameName.length > 0 ? this.gameName : this.titleId,
      category: this.category,
      note: this.note,
      inGame: this.inGame,
      includeSave: this.includeSave,
      includeShaders: this.includeShaders,
      includeFrames: this.includeFrames
    });
    this.busy = false;
    if (!res.ok) {
      this.statusMsg = '打包失败：' + res.error;
      return null;
    }
    this.lastZipPath = res.zipPath;
    const kb: number = Math.max(1, Math.round(res.zipBytes / 1024));
    this.statusMsg = `已生成诊断包（${kb} KB，存档 ${res.saveFiles} 项，着色器 ${res.shaderFiles} 项）`;
    return res;
  }

  private async doExportFile(): Promise<void> {
    if (this.busy) return;
    const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
    if (!ctx) return;
    let zip: string = this.lastZipPath;
    if (zip.length === 0) {
      const r = await this.ensureBundle();
      if (!r || r.zipPath.length === 0) return;
      zip = r.zipPath;
    }
    try {
      const saved: boolean = await exportReportWithPicker(ctx, zip, this.titleId, this.gameName);
      if (saved) {
        this.statusMsg = '已保存到文件，可直接通过微信/QQ/GitHub 发送';
        promptAction.showToast({ message: '诊断包已保存到文件', duration: 3000 });
      }
    } catch (e) {
      this.statusMsg = '导出失败：' + (e instanceof Error ? e.message : JSON.stringify(e));
    }
  }

  private async doUpload(): Promise<void> {
    if (this.busy) return;
    const ctx = this.getUIContext().getHostContext() as common.Context | undefined;
    if (!ctx) return;
    let zip: string = this.lastZipPath;
    if (zip.length === 0) {
      const r = await this.ensureBundle();
      if (!r || r.zipPath.length === 0) return;
      zip = r.zipPath;
    }
    this.busy = true;
    this.statusMsg = '正在上传诊断包…';
    const up: UploadResult = await uploadReportBundle(ctx, zip, this.titleId, this.category);
    this.busy = false;
    if (up.ok) {
      this.diagCode = up.code.length > 0 ? up.code : '已上传';
      this.statusMsg = `上传成功！诊断码：${this.diagCode}`;
      this.lastZipPath = '';
      promptAction.showToast({ message: `上传成功，诊断码 ${this.diagCode}`, duration: 3500 });
    } else {
      this.statusMsg = '上传失败：' + up.error;
    }
  }

  private async doCopyIssue(): Promise<void> {
    const md: string = formatIssueTemplate(
      this.titleId,
      this.gameName.length > 0 ? this.gameName : this.titleId,
      this.category,
      this.note,
      this.diagCode
    );
    const ok: boolean = await copyToClipboard(md);
    promptAction.showToast({
      message: ok ? '已复制诊断摘要与 Issue 模板到剪贴板' : '复制失败',
      duration: 2500
    });
  }

  build() {
    if (this.visible) {
      Stack({ alignContent: Alignment.Center }) {
        Column()
          .width('100%')
          .height('100%')
          .backgroundColor('rgba(0,0,0,0.68)')
          .onClick(() => { if (!this.busy) this.onClose(); })

        Scroll() {
          Column({ space: Space.s2 + 2 }) {
            Row() {
              Column({ space: 2 }) {
                Text('故障上报与诊断打包')
                  .fontSize(Font.title - 1)
                  .fontWeight(FontWeight.Bold)
                  .fontColor(TextToken.primary)
                Text(`${this.gameName.length > 0 ? this.gameName : this.titleId} · 无需电脑 hdc`)
                  .fontSize(Font.caption)
                  .fontColor(TextToken.secondary)
              }.layoutWeight(1).alignItems(HorizontalAlign.Start)

              Button('✕')
                .fontSize(Font.label)
                .fontColor(TextToken.secondary)
                .backgroundColor('rgba(255,255,255,0.08)')
                .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
                .borderRadius(Radius.full)
                .width(34)
                .height(34)
                .padding(0)
                .enabled(!this.busy)
                .onClick(() => this.onClose())
                .accessibilityText('关闭')
            }.width('100%')

            // Symptom chips (fits cleanly on 1 row in landscape)
            Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Start }) {
              ForEach(SYMPTOMS, (sym: string) => {
                Button(sym)
                  .fontSize(Font.caption)
                  .fontWeight(this.category === sym ? FontWeight.Bold : FontWeight.Regular)
                  .fontColor(this.category === sym ? '#05070B' : TextToken.secondary)
                  .backgroundColor(this.category === sym ? '#F8FAFC' : 'rgba(255,255,255,0.06)')
                  .border({ width: 1, color: this.category === sym ? '#FFFFFF' : 'rgba(255,255,255,0.10)', radius: Radius.full })
                  .borderRadius(Radius.full)
                  .height(30)
                  .padding({ left: 11, right: 11 })
                  .margin({ right: 6, bottom: 6 })
                  .onClick(() => { this.category = sym; this.lastZipPath = ''; })
              }, (sym: string) => sym)
            }.width('100%')

            TextInput({ text: this.note, placeholder: '简述触发步骤或现象（可选，例如：进神庙后花屏）' })
              .fontSize(Font.caption + 1)
              .fontColor(TextToken.primary)
              .placeholderColor(TextToken.tertiary)
              .backgroundColor('rgba(255,255,255,0.06)')
              .border({ width: 1, color: 'rgba(255,255,255,0.12)', radius: Radius.full })
              .borderRadius(Radius.full)
              .padding({ left: Space.s4, right: Space.s4 })
              .height(36)
              .width('100%')
              .onChange((v: string) => { this.note = v; this.lastZipPath = ''; })

            Row({ space: Space.s4 }) {
              Row({ space: 6 }) {
                Toggle({ type: ToggleType.Checkbox, isOn: this.includeSave })
                  .selectedColor(Semantic.success)
                  .onChange((v: boolean) => { this.includeSave = v; this.lastZipPath = ''; })
                Text('附带存档').fontSize(Font.caption).fontColor(TextToken.secondary)
              }
              Row({ space: 6 }) {
                Toggle({ type: ToggleType.Checkbox, isOn: this.includeShaders })
                  .selectedColor(Semantic.success)
                  .onChange((v: boolean) => { this.includeShaders = v; this.lastZipPath = ''; })
                Text('缺失着色器').fontSize(Font.caption).fontColor(TextToken.secondary)
              }
              if (this.inGame) {
                Row({ space: 6 }) {
                  Toggle({ type: ToggleType.Checkbox, isOn: this.includeFrames })
                    .selectedColor(Semantic.success)
                    .onChange((v: boolean) => { this.includeFrames = v; })
                  Text('导出帧历史').fontSize(Font.caption).fontColor(TextToken.secondary)
                }
              }
            }.width('100%')

            if (this.diagCode.length > 0) {
              Row({ space: Space.s2 }) {
                Text(`诊断码: ${this.diagCode}`)
                  .fontSize(Font.body)
                  .fontWeight(FontWeight.Bold)
                  .fontColor(Semantic.success)
                  .layoutWeight(1)
                Button('复制诊断码')
                  .fontSize(Font.caption)
                  .fontWeight(FontWeight.Bold)
                  .fontColor('#D1FAE5')
                  .backgroundColor('rgba(16,185,129,0.22)')
                  .border({ width: 1, color: 'rgba(52,211,153,0.42)', radius: Radius.full })
                  .borderRadius(Radius.full)
                  .height(30)
                  .padding({ left: 12, right: 12 })
                  .onClick(() => { copyToClipboard(this.diagCode); promptAction.showToast({ message: '已复制 ' + this.diagCode }); })
              }
              .width('100%')
              .padding(Space.s3)
              .backgroundColor('rgba(16,185,129,0.10)')
              .border({ width: 1, color: 'rgba(52,211,153,0.34)', radius: 14 })
              .borderRadius(14)
            }

            if (this.statusMsg.length > 0) {
              Text(this.statusMsg)
                .fontSize(Font.caption)
                .fontColor(TextToken.secondary)
                .width('100%')
            }

            Row({ space: Space.s2 }) {
              Button(this.busy ? '处理中…' : '保存到文件 (.zip)')
                .layoutWeight(1)
                .height(38)
                .fontSize(Font.caption + 1)
                .fontWeight(FontWeight.Bold)
                .fontColor('#05070B')
                .backgroundColor('#F8FAFC')
                .borderRadius(Radius.full)
                .enabled(!this.busy)
                .onClick(() => { this.doExportFile(); })

              Button('上传获取诊断码')
                .layoutWeight(1)
                .height(38)
                .fontSize(Font.caption + 1)
                .fontColor(TextToken.primary)
                .backgroundColor('rgba(255,255,255,0.08)')
                .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: Radius.full })
                .borderRadius(Radius.full)
                .enabled(!this.busy)
                .onClick(() => { this.doUpload(); })
            }.width('100%')

            Button('复制 GitHub Issue 诊断摘要')
              .width('100%')
              .height(34)
              .fontSize(Font.caption)
              .fontColor(TextToken.secondary)
              .backgroundColor('rgba(255,255,255,0.05)')
              .borderRadius(Radius.full)
              .enabled(!this.busy)
              .onClick(() => { this.doCopyIssue(); })
          }
          .padding({ left: 22, right: 22, top: 18, bottom: 16 })
        }
        .width('90%')
        .constraintSize({ maxWidth: 620, maxHeight: '90%' })
        .linearGradient({
          angle: 160,
          colors: [['rgba(26,32,46,0.94)', 0.0], ['rgba(11,14,22,0.96)', 1.0]]
        })
        .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
        .border({ width: 1, color: 'rgba(255,255,255,0.14)', radius: 26 })
        .borderRadius(26)
        .shadow({ radius: 56, color: 'rgba(0,0,0,0.72)', offsetX: 0, offsetY: 18 })
      }
      .width('100%')
      .height('100%')
      .zIndex(Z.sheet + 10)
    }
  }
}
