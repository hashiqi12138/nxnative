import { describe, it, expect } from '@ohos/hypium';
import { KEY_LAST_EXITED_TITLE, KEY_LAST_RESTART_AT } from '../../../main/ets/common/ExitFlow';

export default function exitFlowTest(): void {
  describe('ExitFlowSuite', () => {
    it('exports_storage_keys', 0, () => {
      expect(KEY_LAST_EXITED_TITLE).assertEqual('lastExitedTitle');
      expect(KEY_LAST_RESTART_AT).assertEqual('lastRestartAt');
    });
  });
}
