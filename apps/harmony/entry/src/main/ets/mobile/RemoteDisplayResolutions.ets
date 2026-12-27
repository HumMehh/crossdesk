import { tr } from './Localization';

export interface ResolutionMode { width: number; height: number; }
export interface ResolutionPreference extends ResolutionMode { display_key: string; pixel_size?: ResolutionMode; }
export interface ResolutionDisplay extends ResolutionPreference {
  display_id: number; display_key: string; width: number; height: number; modes: ResolutionMode[];
}
export interface ResolutionRequest extends ResolutionMode {
  display_id: number; display_key: string; width: number; height: number; request_id: number; accepted: boolean;
}
export function resolutionLabel(mode: ResolutionMode): string { return `${mode.width} × ${mode.height}`; }
function gcd(a: number, b: number): number { while (b !== 0) { const t = a % b; a = b; b = t; } return a; }
// Every resolution shows its aspect ratio so the user can compare shapes at a
// glance. Common ratios use their familiar names, others fall back to a
// simplified integer ratio (or a decimal when it does not reduce cleanly).
export function aspectRatioLabel(mode: ResolutionMode): string {
  if (!mode || mode.width <= 0 || mode.height <= 0) return '';
  const ratio = mode.width / mode.height;
  const common: string[] = ['21:9', '16:9', '16:10', '3:2', '4:3', '5:4', '1:1'];
  const values: number[] = [21 / 9, 16 / 9, 16 / 10, 3 / 2, 4 / 3, 5 / 4, 1];
  for (let i = 0; i < values.length; i++) {
    if (Math.abs(ratio - values[i]) / values[i] <= 0.02) return common[i];
  }
  const divisor = gcd(mode.width, mode.height);
  const w = mode.width / divisor, h = mode.height / divisor;
  if (w <= 32 && h <= 32) return `${w}:${h}`;
  return `${ratio.toFixed(2)}:1`;
}

// Five scaling tiers derived from the tablet panel (2800x1840, 1.52 aspect).
// 1400x920 is the only exact 2x step, so it is the sharpest starting point.
export interface ResolutionTier { width: number; height: number; scale: number; name: string; note: string; }
export const resolutionTiers: ResolutionTier[] = [
  { width: 1920, height: 1264, scale: 1.46, name: '最大空间', note: 'UI 最小、空间最大，非整数缩放略软' },
  { width: 1680, height: 1104, scale: 1.67, name: '偏重空间', note: 'UI 偏小、空间宽裕，适合多窗口' },
  { width: 1440, height: 810, scale: 1.94, name: '16:9 留边', note: '上下留黑边，避开鸿蒙系统手势区' },
  { width: 1400, height: 920, scale: 2.0, name: '均衡首选', note: '整数 2x，最锐利，推荐日常使用' },
  { width: 1280, height: 840, scale: 2.19, name: '偏重阅读', note: 'UI 偏大，适合长文与触控' },
  { width: 1120, height: 736, scale: 2.5, name: '最舒适阅读', note: '整数 2.5x，UI 最大最易点' },
];
export function resolutionTier(mode: ResolutionMode): ResolutionTier | undefined {
  return resolutionTiers.find((tier: ResolutionTier) => tier.width === mode.width && tier.height === mode.height);
}
export function resolutionMenuLabel(mode: ResolutionMode): string {
  const tier = resolutionTier(mode);
  const ratio = aspectRatioLabel(mode);
  if (!tier) return `${resolutionLabel(mode)} · ${ratio}`;
  const scale = tier.scale === 2 || tier.scale === 2.5 ? `${tier.scale.toFixed(1)}x` : `≈${tier.scale.toFixed(2)}x`;
  return `${tier.name} · ${tier.width} × ${tier.height} · ${ratio} · ${scale}`;
}
function tierRank(mode: ResolutionMode): number {
  const index = resolutionTiers.findIndex((tier: ResolutionTier) => tier.width === mode.width && tier.height === mode.height);
  return index < 0 ? resolutionTiers.length : index;
}
// Tiers first (in the documented order), then every other mode by area.
export function orderResolutionModes(modes: ResolutionMode[]): ResolutionMode[] {
  return modes.slice().sort((a: ResolutionMode, b: ResolutionMode) => {
    const rank = tierRank(a) - tierRank(b);
    if (rank !== 0) return rank;
    return b.width * b.height - a.width * a.height;
  });
}
function sameMode(a: ResolutionMode, b: ResolutionMode): boolean { return a.width === b.width && a.height === b.height; }
function validMode(mode: ResolutionMode): boolean {
  return !!mode && Number.isInteger(mode.width) && Number.isInteger(mode.height) &&
    mode.width > 0 && mode.width <= 32768 && mode.height > 0 && mode.height <= 32768;
}
export function validResolutionPreference(value: ResolutionPreference): boolean {
  if (!validMode(value) || (value.pixel_size !== undefined && !validMode(value.pixel_size)) ||
      typeof value.display_key !== 'string' || !value.display_key.length ||
      value.display_key.length > 1024 || value.display_key.includes('\0')) return false;
  const bytes = Array.from(value.display_key).reduce((n: number, c: string) => {
    const point = c.codePointAt(0) ?? 0;
    return n + (point < 128 ? 1 : point < 2048 ? 2 : point < 65536 ? 3 : 4);
  }, 0);
  return bytes <= 1024;
}
function resolutionPreference(value: ResolutionPreference): ResolutionPreference {
  const result: ResolutionPreference = { display_key: value.display_key, width: value.width, height: value.height };
  if (value.pixel_size) result.pixel_size = { width: value.pixel_size.width, height: value.pixel_size.height };
  return result;
}
export function readResolutionPreferences(text: string): ResolutionPreference[] {
  if (text.length > 65536) return [];
  try {
    const values = JSON.parse(text) as ResolutionPreference[];
    if (!Array.isArray(values) || values.length > 32) return [];
    const keys: string[] = [];
    const result: ResolutionPreference[] = [];
    for (const value of values) {
      if (!validResolutionPreference(value) || keys.includes(value.display_key)) return [];
      keys.push(value.display_key);
      result.push(resolutionPreference(value));
    }
    return result;
  } catch { return []; }
}
export class RemoteResolutionStore {
  private read: (key: string) => string;
  private write: (key: string, value: string) => void;
  constructor(read: (key: string) => string, write: (key: string, value: string) => void) {
    this.read = read; this.write = write;
  }
  load(scope: string, id: string): ResolutionPreference[] {
    if (!id) return [];
    try { return readResolutionPreferences(this.read(`resolutions:${JSON.stringify([scope, id])}`)); }
    catch { return []; }
  }
  remember(scope: string, id: string, preference: ResolutionPreference): void {
    if (!id || !validResolutionPreference(preference)) return;
    try {
      const values = this.load(scope, id).filter((value: ResolutionPreference) => value.display_key !== preference.display_key);
      if (values.length >= 32) values.shift();
      values.push(resolutionPreference(preference));
      this.write(`resolutions:${JSON.stringify([scope, id])}`, JSON.stringify(values));
    } catch { console.warn('Could not save remote display resolution'); }
  }
}
export class RemoteDisplayResolutions {
  displays: ResolutionDisplay[] = [];
  requested?: ResolutionRequest;
  pending: boolean = false;
  failed: boolean = false;
  display(id: number): ResolutionDisplay | undefined { return this.displays.find((d: ResolutionDisplay) => d.display_id === id); }
  begin(id: number, mode: ResolutionMode): ResolutionRequest | undefined {
    const display = this.display(id);
    if (this.pending || !display || !validMode(mode) || sameMode(display, mode) ||
        !display.modes.some((m: ResolutionMode) => sameMode(m, mode))) return undefined;
    const next = ((this.requested?.request_id ?? 0) + 1) >>> 0;
    this.requested = { display_id: id, display_key: display.display_key, width: mode.width,
      height: mode.height, request_id: next || 1, accepted: false };
    this.pending = true; this.failed = false;
    return this.requested;
  }
  expire(id: number): void { if (this.pending && this.requested?.request_id === id) { this.pending = false; this.failed = true; } }
  private valid(displays: ResolutionDisplay[]): boolean {
    if (!Array.isArray(displays) || displays.length > 32) return false;
    const ids: number[] = [];
    for (const d of displays) {
      if (!d || !Number.isInteger(d.display_id) || d.display_id < 0 || d.display_id >= 32 || ids.includes(d.display_id) ||
          !validResolutionPreference(d) || !Array.isArray(d.modes) || d.modes.length > 256 || !d.modes.every((m: ResolutionMode) => validMode(m))) return false;
      ids.push(d.display_id);
    }
    return true;
  }
  host(displays: ResolutionDisplay[]): void {
    if (!this.valid(displays)) return;
    this.displays = displays;
    const request = this.requested;
    if (this.pending && request && !displays.some((d: ResolutionDisplay) =>
      d.display_id === request.display_id && d.display_key === request.display_key &&
        d.modes.some((m: ResolutionMode) => sameMode(m, request)))) this.expire(request.request_id);
  }
  receive(response: ResolutionRequest, displays: ResolutionDisplay[]): ResolutionPreference | undefined {
    const request = this.requested;
    if (!request || !response || response.request_id !== request.request_id || response.display_id !== request.display_id ||
        response.display_key !== request.display_key || !sameMode(response, request) || typeof response.accepted !== 'boolean' || !this.valid(displays)) return undefined;
    this.displays = displays; this.pending = false;
    const confirmed = displays.find((d: ResolutionDisplay) =>
      d.display_id === response.display_id && d.display_key === response.display_key && sameMode(d, response));
    this.failed = !response.accepted || !confirmed;
    return response.accepted && confirmed ? resolutionPreference(confirmed) : undefined;
  }
  feedback(): string { return this.pending ? tr("等待电脑端确认…") : this.failed ? tr("调整失败，请重试。") : ''; }
}
