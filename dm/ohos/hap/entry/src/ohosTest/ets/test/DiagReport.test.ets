import { describe, it, expect } from '@ohos/hypium';
import { PREF_DIAG_RELAY, formatIssueTemplate, DiagStats, BuildInfo } from '../../../main/ets/common/DiagReport';

export default function diagReportTest(): void {
  describe('DiagReportSuite', () => {
    it('exports_pref_key', 0, () => {
      expect(PREF_DIAG_RELAY).assertEqual('diag_relay_url');
    });

    it('formats_issue_template_with_stats_and_note', 0, () => {
      const info: BuildInfo = {
        gitSha: 'deadbeef',
        buildDate: '2026-12-08',
        arch: 'arm64',
        versionName: '0.2.0',
        versionCode: 2099000001,
        deviceModel: 'ALN-AL00',
        osFullName: 'HarmonyOS 6.0',
      };
      const stats: DiagStats = {
        fpsNow: 60.0,
        fpsAvgMs: 16.6,
        fpsAvg10: 59.8,
        frame: 1200,
        shaderHit: 100,
        shaderMiss: 2,
        draws: 350,
        skipProg: 1,
        skipRt: 0,
        skipPipe: 0,
        passes: 8,
        pipesBuilt: 42,
        rssMb: 512,
        vszMb: 2048,
        redCount: 1,
        logCount: 50,
      };
      const md: string = formatIssueTemplate(
        '01007EF00011E000',
        'Breath of the Wild',
        'graphics',
        'flicker in temple',
        info,
        stats,
        ['[RED] sample line']
      );
      expect(md.indexOf('01007EF00011E000') >= 0).assertTrue();
      expect(md.indexOf('flicker in temple') >= 0).assertTrue();
      expect(md.indexOf('[RED] sample line') >= 0).assertTrue();
    });
  });
}
