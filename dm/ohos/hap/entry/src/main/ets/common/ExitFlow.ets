/*
 * ExitFlow.ets - Two-phase seamless game exit back to LibraryPage (Option B).
 *
 * Phase 1: await dmhost.prepareExit() on a native worker thread (flushes saves/recording/cheats,
 *          drains GPU + writes vk_pipeline_cache.bin, deactivates OpenGTX, releases surface) without
 *          blocking the ArkTS UI thread (zero THREAD_BLOCK_3S/6S watchdog risk).
 * Phase 2: ApplicationContext.restartApp(want) on the ArkTS main thread (API 12-20, zero extra ACL),
 *          with 3s cooldown guard (error 16000064) and graceful fallback to stopGame()/terminateSelf().
 */
import dmhost from 'libdmhost.so';
import { common, Want, appRecovery } from '@kit.AbilityKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { preferences } from '@kit.ArkData';

export const KEY_LAST_EXITED_TITLE: string = 'lastExitedTitle';
export const KEY_LAST_RESTART_AT: string = 'lastRestartAt';

const PREPARE_TIMEOUT_MS: number = 3500;
const RESTART_COOLDOWN_MS: number = 3200;
const ERR_RESTART_TOO_FREQUENT: number = 16000064;

function sleepMs(ms: number): Promise<void> {
  // Strictly >= 1 ms to satisfy nxguards.py arkts_watchdog (never setTimeout(..., 0)).
  const wait: number = ms < 100 ? 100 : ms;
  return new Promise<void>((resolve: () => void) => {
    setTimeout(() => resolve(), wait);
  });
}

function buildRestartWant(ctx: common.UIAbilityContext): Want {
  return {
    bundleName: ctx.abilityInfo.bundleName,
    abilityName: 'EntryAbility',
  };
}

/**
 * Flush host state off the main thread, then cleanly restart the process directly into LibraryPage.
 * Falls back to dmhost.stopGame() + terminateSelf() if restartApp is unavailable or rejected.
 */
export async function exitToLibrary(ctx: common.UIAbilityContext | undefined, titleId: string): Promise<void> {
  dmhost.log(`exitFlow: preparing exit for ${titleId || 'unknown'}`);
  try {
    dmhost.setPad(0, 0, 0, 0, 0);
  } catch (e) {
    // ignore if pad not ready
  }

  // Phase 1: bounded off-main-thread native teardown.
  try {
    const prep: Promise<void> = Promise.resolve(dmhost.prepareExit() as Promise<void>);
    const cap: Promise<void> = sleepMs(PREPARE_TIMEOUT_MS);
    await Promise.race([prep, cap]);
  } catch (e) {
    const why: string = e instanceof Error ? e.message : JSON.stringify(e);
    dmhost.log(`exitFlow: prepareExit failed: ${why}`);
  }

  // Persist last exited title in preferences so LibraryPage focuses it even without Want parameters.
  if (ctx && titleId.length > 0) {
    try {
      const lib = await preferences.getPreferences(ctx, 'library');
      lib.putSync(KEY_LAST_EXITED_TITLE, titleId);
      await lib.flush();
    } catch (e) {
      // non-fatal
    }
  }

  // Phase 2: ApplicationContext.restartApp(want) with 3s cooldown protection.
  if (ctx) {
    const lastAt: number = AppStorage.get<number>(KEY_LAST_RESTART_AT) ?? 0;
    const elapsed: number = Date.now() - lastAt;
    if (lastAt > 0 && elapsed >= 0 && elapsed < RESTART_COOLDOWN_MS) {
      const wait: number = RESTART_COOLDOWN_MS - elapsed;
      dmhost.log(`exitFlow: waiting ${wait} ms for restartApp cooldown`);
      await sleepMs(wait);
    }

    for (let attempt: number = 0; attempt < 2; attempt++) {
      try {
        const appCtx: common.ApplicationContext = ctx.getApplicationContext();
        const want: Want = buildRestartWant(ctx);
        dmhost.log(`exitFlow: calling restartApp (attempt ${attempt + 1})`);
        appCtx.restartApp(want);
        return;
      } catch (e) {
        const err = e as BusinessError;
        const code: number = typeof err?.code === 'number' ? err.code : -1;
        const msg: string = typeof err?.message === 'string' ? err.message : JSON.stringify(e);
        dmhost.log(`exitFlow: restartApp failed (code=${code}): ${msg}`);
        if (code === ERR_RESTART_TOO_FREQUENT && attempt === 0) {
          await sleepMs(RESTART_COOLDOWN_MS);
          continue;
        }
        break;
      }
    }

    try {
      dmhost.log('exitFlow: trying appRecovery.restartApp fallback');
      appRecovery.setRestartWant(buildRestartWant(ctx));
      appRecovery.restartApp();
      return;
    } catch (e) {
      const why: string = e instanceof Error ? e.message : JSON.stringify(e);
      dmhost.log(`exitFlow: appRecovery.restartApp failed: ${why}`);
    }
  }

  // Fallback: process was backgrounded or restartApp was refused.
  dmhost.log('exitFlow: falling back to stopGame + terminateSelf');
  try {
    dmhost.stopGame();
  } catch (e) {
    const why: string = e instanceof Error ? e.message : JSON.stringify(e);
    dmhost.log(`exitFlow: stopGame threw: ${why}`);
  }
  if (ctx) {
    try {
      await ctx.terminateSelf();
    } catch (e) {
      const why: string = e instanceof Error ? e.message : JSON.stringify(e);
      dmhost.log(`exitFlow: terminateSelf failed: ${why}`);
    }
  }
}
