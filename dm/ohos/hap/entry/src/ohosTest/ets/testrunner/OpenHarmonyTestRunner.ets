import { TestRunner } from '@kit.TestKit';
import { AbilityDelegatorRegistry } from '@kit.TestKit';

export default class OpenHarmonyTestRunner implements TestRunner {
  onPrepare(): void {
  }

  onRun(): void {
    const delegator = AbilityDelegatorRegistry.getAbilityDelegator();
    const args = AbilityDelegatorRegistry.getArguments();
    const bundleName = args.bundleName;
    const moduleName = args.moduleName;
    const testAbilityName = `${bundleName}.TestAbility`;
    delegator.startAbility({
      bundleName: bundleName,
      moduleName: moduleName,
      abilityName: testAbilityName,
    });
  }
}
