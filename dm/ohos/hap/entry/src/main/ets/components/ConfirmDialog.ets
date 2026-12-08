/*
 * ConfirmDialog.ets - Frosted glass modal confirmation dialog (Phase 2).
 */

import { Bg, Surface, Text as TextToken, Semantic, Space, Font, Radius, Z, Size } from '../theme/Tokens';

@Component
export struct ConfirmDialog {
  @Prop visible: boolean = false;
  @Prop title: string = '';
  @Prop body: string = '';
  @Prop confirmLabel: string = '确认';
  @Prop cancelLabel: string = '取消';
  @Prop destructive: boolean = false;
  onConfirm: () => void = () => {};
  onCancel: () => void = () => {};

  build() {
    if (this.visible) {
      Stack() {
        Column()
          .width('100%')
          .height('100%')
          .backgroundColor(Bg.overlay)
          .onClick(() => this.onCancel())

        Column({ space: Space.s4 }) {
          Text(this.title)
            .fontSize(Font.title)
            .fontWeight(FontWeight.Bold)
            .fontColor(TextToken.primary)
            .maxLines(2)
            .width('100%')
            .textAlign(TextAlign.Start)

          if (this.body.length > 0) {
            Text(this.body)
              .fontSize(Font.label)
              .fontColor(TextToken.secondary)
              .lineHeight(22)
              .width('100%')
              .textAlign(TextAlign.Start)
          }

          Row({ space: Space.s3 }) {
            Blank()
            Button(this.cancelLabel)
              .fontSize(Font.label)
              .fontColor(TextToken.secondary)
              .backgroundColor(Bg.card)
              .border({ width: 1, color: Surface.hairlineSoft, radius: Radius.full })
              .borderRadius(Radius.full)
              .height(Size.buttonMd)
              .padding({ left: Space.s5, right: Space.s5 })
              .onClick(() => this.onCancel())
            Button(this.confirmLabel)
              .fontSize(Font.label)
              .fontWeight(FontWeight.Bold)
              .fontColor(this.destructive ? Semantic.danger : TextToken.inverse)
              .backgroundColor(this.destructive ? Semantic.dangerSoft : Semantic.accent)
              .border(this.destructive
                ? { width: 1, color: Semantic.danger, radius: Radius.full }
                : { width: 0, color: 'rgba(0,0,0,0)', radius: Radius.full })
              .borderRadius(Radius.full)
              .height(Size.buttonMd)
              .padding({ left: Space.s5, right: Space.s5 })
              .onClick(() => this.onConfirm())
          }
          .width('100%')
        }
        .width('86%')
        .constraintSize({ maxWidth: Size.dialogWidth })
        .padding(Space.s5)
        .backgroundColor(Surface.glassDark)
        .backgroundBlurStyle(BlurStyle.Thick, { colorMode: ThemeColorMode.DARK })
        .borderRadius(Radius.lg)
        .border({ width: 1, color: Surface.hairlineTop, radius: Radius.lg })
        .shadow({ radius: 32, color: 'rgba(0,0,0,0.55)', offsetX: 0, offsetY: 12 })
      }
      .width('100%')
      .height('100%')
      .zIndex(Z.modal)
      .alignContent(Alignment.Center)
    }
  }
}
