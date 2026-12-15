import { useEffect, useState } from 'react';
import {
  Scan, ArrowDownToLine, Box, EyeOff, Glasses, Camera, MonitorUp, Maximize, Minimize, Wifi, WifiOff
} from 'lucide-react';
import type { Cfg, SetValueFn } from './cfg';
import type { VideoQuality } from './stream';

export interface ActionBarProps {
  send: (obj: unknown) => void;
  cfg: Cfg | null;
  setValue: SetValueFn;
  videoOn: boolean;
  onVideoToggle: (on: boolean) => void;
  videoQuality: VideoQuality;
  onVideoQuality: (q: VideoQuality) => void;
  streamAvailable: boolean;
  /** Take a screenshot on the PC and download it to this device. */
  onShot: () => void;
  /** Watch-only role: only the brand + stream controls are shown. */
  readOnly?: boolean;
}

const SPEED_MIN = 0.1;
const SPEED_MAX = 10;
const SPEED_DEFAULT = 2;
const clamp = (v: number, lo: number, hi: number) => Math.min(hi, Math.max(lo, v));
const sliderToSpeed = (t: number) => SPEED_MIN * Math.pow(SPEED_MAX / SPEED_MIN, t);
const speedToSlider = (v: number) => Math.log(v / SPEED_MIN) / Math.log(SPEED_MAX / SPEED_MIN);

const VQ_OPTIONS: ReadonlyArray<readonly [VideoQuality, string]> = [
  ['low', 'Low'],
  ['med', 'Med'],
  ['high', 'High'],
];

export default function ActionBar({
  send, cfg, setValue, videoOn, onVideoToggle, videoQuality, onVideoQuality, streamAvailable, onShot,
  readOnly = false,
}: ActionBarProps) {
  const cmd = (n: string) => () => send({ t: 'cmd', n });
  const speed = clamp(cfg?.speed ?? SPEED_DEFAULT, SPEED_MIN, SPEED_MAX);

  const [webFs, setWebFs] = useState(false);
  const [fsHint, setFsHint] = useState<string | null>(null);

  useEffect(() => {
    const onFs = () => {
      const doc = document as Document & { webkitFullscreenElement?: Element | null };
      setWebFs(Boolean(document.fullscreenElement || doc.webkitFullscreenElement));
    };
    document.addEventListener('fullscreenchange', onFs);
    document.addEventListener('webkitfullscreenchange', onFs);
    return () => {
      document.removeEventListener('fullscreenchange', onFs);
      document.removeEventListener('webkitfullscreenchange', onFs);
    };
  }, []);

  const toggleWebFullscreen = () => {
    const doc = document as Document & {
      webkitFullscreenElement?: Element | null;
      webkitExitFullscreen?: () => Promise<void> | void;
    };
    const root = document.documentElement as HTMLElement & {
      webkitRequestFullscreen?: () => Promise<void> | void;
    };
    if (doc.fullscreenElement || doc.webkitFullscreenElement) {
      if (doc.exitFullscreen) doc.exitFullscreen().catch(() => {});
      else if (doc.webkitExitFullscreen) doc.webkitExitFullscreen();
      return;
    }
    if (root.requestFullscreen) {
      root.requestFullscreen().catch(() => setFsHint('Fullscreen blocked by browser'));
    } else if (root.webkitRequestFullscreen) {
      root.webkitRequestFullscreen();
    } else {
      setFsHint('iOS: Share -> Add to Home Screen for fullscreen');
      setTimeout(() => setFsHint(null), 4000);
    }
  };

  return (
    <div className="toolbar">
      {/* Brand */}
      <div className="toolbar-brand">
        <div className="toolbar-brand-dot" />
        <span className="toolbar-brand-name">ViitorXPC</span>
      </div>

      {/* PC view presets */}
      {!readOnly && (
      <div className="toolbar-group toolbar-group--dup" aria-label="PC views">
        <button className="toolbar-btn toolbar-btn--icon" onClick={cmd('frame')} title="Frame all points (PC)" aria-label="Frame all points">
          <Scan size={15} />
        </button>
        <button className="toolbar-btn toolbar-btn--icon" onClick={cmd('preset7')} title="Top view (PC)" aria-label="Top view">
          <ArrowDownToLine size={15} />
        </button>
        <button className="toolbar-btn toolbar-btn--icon" onClick={cmd('preset1')} title="Front view (PC)" aria-label="Front view">
          <span className="toolbar-btn-label">F</span>
        </button>
        <button className="toolbar-btn toolbar-btn--icon" onClick={cmd('preset3')} title="Side view (PC)" aria-label="Side view">
          <span className="toolbar-btn-label">S</span>
        </button>
      </div>
      )}

      {!readOnly && <div className="toolbar-divider toolbar-group--dup" />}

      {/* PC display toggles & capture */}
      {!readOnly && (
      <div className="toolbar-group toolbar-group--dup" aria-label="PC controls">
        <button
          className={`toolbar-btn toolbar-btn--icon${cfg?.ortho ? ' active' : ''}`}
          onClick={() => { if (cfg) setValue('ortho', !cfg.ortho); }}
          title="Toggle orthographic (PC)"
          aria-label="Toggle orthographic"
        >
          <Box size={15} />
        </button>
        <button
          className={`toolbar-btn toolbar-btn--icon${cfg && !cfg.ui ? ' active' : ''}`}
          onClick={() => { if (cfg) setValue('ui', !cfg.ui); }}
          title="Hide/show PC UI"
          aria-label="Hide/show PC UI"
        >
          <EyeOff size={15} />
        </button>
        <button
          className={`toolbar-btn toolbar-btn--icon${cfg?.stereo ? ' active' : ''}`}
          onClick={() => { if (cfg) setValue('stereo', !cfg.stereo); }}
          title="Toggle stereo 3D (PC)"
          aria-label="Toggle stereo 3D"
        >
          <Glasses size={15} />
        </button>
        <button className="toolbar-btn toolbar-btn--icon" onClick={onShot} title="Take screenshot on the PC and download it here" aria-label="Take screenshot">
          <Camera size={15} />
        </button>
        <button className="toolbar-btn toolbar-btn--icon" onClick={cmd('fullscreen')} title="Toggle fullscreen on PC" aria-label="Toggle fullscreen on PC">
          <MonitorUp size={15} />
        </button>
      </div>
      )}

      {/* This device: browser fullscreen */}
      <div className="toolbar-divider" />
      <div className="toolbar-group" aria-label="This device">
        <button
          className={`toolbar-btn toolbar-btn--icon${webFs ? ' active' : ''}`}
          onClick={toggleWebFullscreen}
          title={webFs ? 'Exit browser fullscreen' : 'Browser fullscreen (this device)'}
          aria-label={webFs ? 'Exit browser fullscreen' : 'Browser fullscreen'}
        >
          {webFs ? <Minimize size={15} /> : <Maximize size={15} />}
        </button>
        {fsHint && <span className="toolbar-hint">{fsHint}</span>}
      </div>

      {/* Stream */}
      {streamAvailable && (
        <>
          <div className="toolbar-divider" />
          <div className="toolbar-group">
            <button
              className={`toolbar-btn${videoOn ? ' active' : ''}`}
              onClick={() => onVideoToggle(!videoOn)}
              title="Toggle video stream"
            >
              {videoOn ? <Wifi size={13} /> : <WifiOff size={13} />}
              {videoOn ? 'Live' : 'Stream'}
            </button>
            {videoOn && (
              <div className="toolbar-group" role="group" aria-label="Stream quality">
                {VQ_OPTIONS.map(([q, label]) => (
                  <button
                    key={q}
                    className={`toolbar-btn toolbar-btn--compact${videoQuality === q ? ' active' : ''}`}
                    aria-pressed={videoQuality === q}
                    title={`Stream quality: ${label}`}
                    onClick={() => onVideoQuality(q)}
                  >
                    {label[0]}
                  </button>
                ))}
              </div>
            )}
          </div>
        </>
      )}

      <div className="toolbar-spacer" />

      {/* Speed (drivers only) */}
      {!readOnly && (
      <div className="toolbar-speed">
        <span className="toolbar-speed-label">
          Speed {speed < 1 ? speed.toFixed(2) : speed.toFixed(1)}×
        </span>
        <input
          type="range"
          min={0} max={1} step={0.001}
          value={speedToSlider(speed)}
          onChange={(e) => {
            const v = sliderToSpeed(parseFloat(e.target.value));
            setValue('speed', Math.round(v * 100) / 100);
          }}
          onPointerUp={(e) => e.currentTarget.blur()}
          aria-label="Fly speed"
        />
      </div>
      )}
    </div>
  );
}
