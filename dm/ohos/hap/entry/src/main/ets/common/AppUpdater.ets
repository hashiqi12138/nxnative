/*
 * AppUpdater.ets — In-app update checker for NXOHOS (HarmonyOS).
 *
 * Checks GitHub Releases API (hashiqi12138/nxohos) for newer versions with:
 *   - 24-hour automatic cooldown for silent launch checks (manual check bypasses cooldown)
 *   - Strict SemVer comparison (strip leading 'v' and prerelease suffixes)
 *   - Per-version "ignore this version" persistence in 'library' preferences
 *   - Browser open with graceful fallback to clipboard copy
 */

import { http } from '@kit.NetworkKit';
import { common } from '@kit.AbilityKit';
import { preferences } from '@kit.ArkData';
import { getBuildInfo, copyToClipboard } from './DiagReport';

export const RELEASES_API_URL: string = 'https://api.github.com/repos/hashiqi12138/nxohos/releases/latest';
export const RELEASES_PAGE_URL: string = 'https://github.com/hashiqi12138/nxohos/releases/latest';
const PREF_LIBRARY: string = 'library';
const KEY_LAST_CHECK_MS: string = 'update_last_check_ms';
const KEY_DISMISSED_VER: string = 'update_dismissed_ver';
const CHECK_COOLDOWN_MS: number = 24 * 60 * 60 * 1000;

export interface UpdateRelease {
  version: string;
  tag: string;
  title: string;
  notes: string;
  htmlUrl: string;
  downloadUrl: string;
  publishedAt: string;
}

export interface UpdateCheckResult {
  ok: boolean;
  hasUpdate: boolean;
  currentVersion: string;
  release: UpdateRelease | null;
  error: string;
  skipped: boolean;
}

/** Normalize a version tag like 'v0.9.0-rc1' -> '0.9.0'. */
export function normalizeVersion(raw: string): string {
  let s: string = raw.trim();
  if (s.startsWith('v') || s.startsWith('V')) {
    s = s.substring(1);
  }
  const dashIdx: number = s.indexOf('-');
  if (dashIdx >= 0) {
    s = s.substring(0, dashIdx);
  }
  const plusIdx: number = s.indexOf('+');
  if (plusIdx >= 0) {
    s = s.substring(0, plusIdx);
  }
  return s.trim();
}

/** Compare two dotted numeric versions. Returns >0 if a > b, <0 if a < b, 0 if equal. */
export function compareVersions(a: string, b: string): number {
  const pa: string[] = normalizeVersion(a).split('.');
  const pb: string[] = normalizeVersion(b).split('.');
  const len: number = Math.max(pa.length, pb.length);
  for (let i = 0; i < len; i++) {
    const na: number = i < pa.length ? parseInt(pa[i], 10) : 0;
    const nb: number = i < pb.length ? parseInt(pb[i], 10) : 0;
    const va: number = isNaN(na) ? 0 : na;
    const vb: number = isNaN(nb) ? 0 : nb;
    if (va !== vb) {
      return va > vb ? 1 : -1;
    }
  }
  return 0;
}

function summarizeNotes(body: string): string {
  const trimmed: string = body.trim();
  if (trimmed.length === 0) {
    return '包含性能改进与稳定性修复。';
  }
  const lines: string[] = trimmed.split('\n')
    .map((l: string): string => l.trim())
    .filter((l: string): boolean => l.length > 0 && !l.startsWith('<!--'));
  const clipped: string[] = lines.slice(0, 12);
  let out: string = clipped.join('\n');
  if (out.length > 600) {
    out = out.substring(0, 597) + '...';
  }
  return out;
}

/** Parse GitHub Releases API JSON into UpdateRelease. */
export function parseReleaseJson(jsonText: string): UpdateRelease | null {
  try {
    const data = JSON.parse(jsonText) as Record<string, Object>;
    const tagRaw = data['tag_name'];
    const tag: string = typeof tagRaw === 'string' ? tagRaw.trim() : '';
    const version: string = normalizeVersion(tag);
    if (version.length === 0) {
      return null;
    }
    const nameRaw = data['name'];
    const title: string = typeof nameRaw === 'string' && nameRaw.trim().length > 0 ? nameRaw.trim() : `NXOHOS ${tag}`;
    const bodyRaw = data['body'];
    const notes: string = summarizeNotes(typeof bodyRaw === 'string' ? bodyRaw : '');
    const htmlRaw = data['html_url'];
    const htmlUrl: string = typeof htmlRaw === 'string' && htmlRaw.length > 0 ? htmlRaw : RELEASES_PAGE_URL;
    const pubRaw = data['published_at'];
    const publishedAt: string = typeof pubRaw === 'string' && pubRaw.length >= 10 ? pubRaw.substring(0, 10) : '';

    let downloadUrl: string = htmlUrl;
    const assetsRaw = data['assets'];
    if (Array.isArray(assetsRaw)) {
      const assets = assetsRaw as Record<string, Object>[];
      for (let i = 0; i < assets.length; i++) {
        const a = assets[i];
        const aName = a['name'];
        const aUrl = a['browser_download_url'];
        if (typeof aName === 'string' && typeof aUrl === 'string' && aName.toLowerCase().endsWith('.hap')) {
          downloadUrl = aUrl;
          break;
        }
      }
    }

    return {
      version: version,
      tag: tag,
      title: title,
      notes: notes,
      htmlUrl: htmlUrl,
      downloadUrl: downloadUrl,
      publishedAt: publishedAt
    };
  } catch (_e) {
    return null;
  }
}

/**
 * Check for a newer app release.
 * When `force` is false (auto launch check), honors 24h cooldown and dismissed version.
 * When `force` is true (manual Settings check), always queries network and ignores dismissed version.
 */
export async function checkForAppUpdate(
  ctx: common.Context | undefined,
  force: boolean = false
): Promise<UpdateCheckResult> {
  const currentVersion: string = normalizeVersion(getBuildInfo().versionName);
  let dismissedVer: string = '';

  if (ctx !== undefined) {
    try {
      const prefs = await preferences.getPreferences(ctx, PREF_LIBRARY);
      const lastCheck = Number(await prefs.get(KEY_LAST_CHECK_MS, 0));
      dismissedVer = String(await prefs.get(KEY_DISMISSED_VER, ''));
      if (!force && lastCheck > 0 && (Date.now() - lastCheck) < CHECK_COOLDOWN_MS) {
        return {
          ok: true,
          hasUpdate: false,
          currentVersion: currentVersion,
          release: null,
          error: '',
          skipped: true
        };
      }
    } catch (_e) {
      // Proceed even if preferences read fails
    }
  }

  const req = http.createHttp();
  try {
    const resp = await req.request(RELEASES_API_URL, {
      method: http.RequestMethod.GET,
      header: {
        'Accept': 'application/vnd.github+json',
        'User-Agent': `nx2ohos-app/${currentVersion}`
      },
      expectDataType: http.HttpDataType.STRING,
      connectTimeout: 8000,
      readTimeout: 10000
    });

    if (resp.responseCode < 200 || resp.responseCode >= 300 || typeof resp.result !== 'string') {
      return {
        ok: false,
        hasUpdate: false,
        currentVersion: currentVersion,
        release: null,
        error: `检查失败 (HTTP ${resp.responseCode})`,
        skipped: false
      };
    }

    const release: UpdateRelease | null = parseReleaseJson(resp.result);
    if (release === null) {
      return {
        ok: false,
        hasUpdate: false,
        currentVersion: currentVersion,
        release: null,
        error: '版本信息解析失败',
        skipped: false
      };
    }

    if (ctx !== undefined) {
      try {
        const prefs = await preferences.getPreferences(ctx, PREF_LIBRARY);
        await prefs.put(KEY_LAST_CHECK_MS, Date.now());
        await prefs.flush();
      } catch (_e) {
        // Ignore persistence errors
      }
    }

    const isNewer: boolean = compareVersions(release.version, currentVersion) > 0;
    const isDismissed: boolean = !force && dismissedVer.length > 0 &&
      compareVersions(release.version, dismissedVer) <= 0;

    return {
      ok: true,
      hasUpdate: isNewer && !isDismissed,
      currentVersion: currentVersion,
      release: release,
      error: '',
      skipped: isNewer && isDismissed
    };
  } catch (_e) {
    return {
      ok: false,
      hasUpdate: false,
      currentVersion: currentVersion,
      release: null,
      error: '网络连接超时，请稍后重试',
      skipped: false
    };
  } finally {
    req.destroy();
  }
}

/** Remember that the user chose to ignore a specific release version. */
export async function dismissUpdateVersion(ctx: common.Context | undefined, version: string): Promise<void> {
  if (ctx === undefined || version.length === 0) {
    return;
  }
  try {
    const prefs = await preferences.getPreferences(ctx, PREF_LIBRARY);
    await prefs.put(KEY_DISMISSED_VER, normalizeVersion(version));
    await prefs.flush();
  } catch (_e) {
    // Best-effort only
  }
}

/** Open the release download link in the system browser; falls back to copying to clipboard. */
export async function openUpdateLink(ctx: common.Context | undefined, url: string): Promise<string> {
  const target: string = url.length > 0 ? url : RELEASES_PAGE_URL;
  if (ctx !== undefined) {
    try {
      const uiCtx = ctx as common.UIAbilityContext;
      await uiCtx.openLink(target, { appLinkingOnly: false });
      return '正在打开浏览器前往下载…';
    } catch (_e1) {
      try {
        const uiCtx = ctx as common.UIAbilityContext;
        await uiCtx.startAbility({
          action: 'ohos.want.action.viewData',
          entities: ['entity.system.browsable'],
          uri: target
        });
        return '正在打开浏览器前往下载…';
      } catch (_e2) {
        // Fall through to clipboard copy
      }
    }
  }
  const copied: boolean = await copyToClipboard(target);
  return copied ? '已复制下载链接，请在浏览器中打开' : `请访问：${target}`;
}
