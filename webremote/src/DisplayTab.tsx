import { useState } from 'react';
import type { Cfg, SetValueFn } from './cfg';
import { Card, ColorRow, Segmented, Select, Slider, Toggle } from './controls';

// Display tab: render quality, point size, color mode (+ solid color when
// colorMode==2), EDL, background, and an Advanced section (LOD/GPU budgets,
// uploads, round/attenuate). All values mirror the server's cfg broadcast;
// edits go out as {"t":"set",...} via setValue.

export interface DisplayTabProps {
  cfg: Cfg | null;
  setValue: SetValueFn;
  streamType: 'jpeg' | 'webrtc';
}

const f0 = (v: number) => v.toFixed(0);
const f1 = (v: number) => v.toFixed(1);

export default function DisplayTab({ cfg, setValue, streamType }: DisplayTabProps) {
  const [advOpen, setAdvOpen] = useState(false);

  if (!cfg) {
    return (
      <div className="panel">
        <p className="panel-empty">Waiting for viewer settings…</p>
      </div>
    );
  }

  return (
    <div className="panel">
      {(cfg.webrtcAvailable || cfg.streamAvailable) && (
        <Card title="Stream Engine">
          <Select
            label="Transport"
            ariaLabel="Stream engine"
            options={['JPEG (Compatible)', 'WebRTC (Fast)']}
            disabledOptions={[false, !cfg.webrtcAvailable]}
            value={streamType === 'webrtc' ? 1 : 0}
            onChange={(i) => setValue('preferredStream', i)}
          />
        </Card>
      )}

      {cfg.splatActive && (
        <Card title="Gaussian Splat">
          <Select
            label="View mode"
            ariaLabel="Splat view mode"
            options={['Gaussian', 'Points (centres)', 'Ellipse rings', 'Solid (depth)']}
            value={cfg.splatRenderMode ?? 0}
            onChange={(i) => setValue('splatRenderMode', i)}
          />
          {(cfg.splatRenderMode ?? 0) === 1 && (
            <Slider
              label="Point size"
              min={1}
              max={12}
              step={0.5}
              value={cfg.splatPointPx ?? 3}
              format={f1}
              onChange={(v) => setValue('splatPointPx', v)}
            />
          )}
          <Select
            label="Colour by"
            ariaLabel="Splat colour mode"
            options={['True Color', 'Opacity', 'Scale', 'Selection', 'Height (Elevation)', 'Depth (Camera)']}
            value={cfg.splatColorMode ?? 0}
            onChange={(i) => setValue('splatColorMode', i)}
          />
          {cfg.splatColorMode === 4 && (
            <>
              <Slider
                label="Elev min"
                min={-500}
                max={500}
                step={0.5}
                value={cfg.splatElevMin ?? 0}
                format={f1}
                onChange={(v) => setValue('splatElevMin', v)}
              />
              <Slider
                label="Elev max"
                min={-500}
                max={500}
                step={0.5}
                value={cfg.splatElevMax ?? 100}
                format={f1}
                onChange={(v) => setValue('splatElevMax', v)}
              />
              <Slider
                label="Contours (0=off)"
                min={0}
                max={50}
                step={0.25}
                value={cfg.splatContourStep ?? 0}
                format={(v) => (v <= 0 ? 'Off' : v.toFixed(2))}
                onChange={(v) => setValue('splatContourStep', v)}
              />
            </>
          )}
          {cfg.splatColorMode === 5 && (
            <>
              <Slider
                label="Depth near"
                min={0.05}
                max={200}
                step={0.25}
                value={cfg.splatDepthMin ?? 0.5}
                format={f1}
                onChange={(v) => setValue('splatDepthMin', v)}
              />
              <Slider
                label="Depth far"
                min={1}
                max={2000}
                step={1}
                value={cfg.splatDepthMax ?? 150}
                format={f0}
                onChange={(v) => setValue('splatDepthMax', v)}
              />
            </>
          )}
          <Select
            label="SH degree"
            ariaLabel="Splat SH degree"
            options={['Off (DC only)', 'Degree 1', 'Degree 3']}
            value={(cfg.splatSHDeg ?? (cfg.splatSH ? 3 : 0)) === 1 ? 1 : (cfg.splatSHDeg ?? (cfg.splatSH ? 3 : 0)) >= 2 ? 2 : 0}
            onChange={(i) => setValue('splatSHDeg', i === 1 ? 1 : i === 2 ? 3 : 0)}
          />
          <Select
            label="Up axis"
            ariaLabel="Splat up axis"
            options={['Y down (3DGS)', 'Y up (glTF)', 'Z up (stored)']}
            value={cfg.splatUpAxis ?? 0}
            onChange={(i) => setValue('splatUpAxis', i)}
          />
          <Slider
            label="Min splat px (LOD)"
            min={0}
            max={4}
            step={0.05}
            value={cfg.splatMinPx ?? 0.5}
            format={(v) => (v <= 0 ? 'Off' : v.toFixed(2))}
            onChange={(v) => setValue('splatMinPx', v)}
          />
          <Toggle
            label="CPU pre-cull"
            on={cfg.splatCpuCull ?? false}
            onChange={(v) => setValue('splatCpuCull', v)}
          />
          <Toggle
            label="Auto near clip"
            on={cfg.splatNearAuto ?? true}
            onChange={(v) => setValue('splatNearAuto', v)}
          />
          {!(cfg.splatNearAuto ?? true) && (
            <Slider
              label="Near clip"
              min={0.0001}
              max={1}
              log
              value={cfg.splatNearClip ?? 0.02}
              format={(v) => v.toFixed(4)}
              onChange={(v) => setValue('splatNearClip', v)}
            />
          )}
        </Card>
      )}

      {cfg.splatActive && (
        <Card title="Background">
          <ColorRow
            label="Background"
            value={cfg.background}
            onChange={(c) => setValue('background', c)}
          />
        </Card>
      )}

      {!cfg.splatActive && (
      <>
      <Card title="Render quality">
        <Segmented
          ariaLabel="Render quality"
          options={['Low', 'Medium', 'High', 'Ultra']}
          value={cfg.quality}
          onChange={(i) => setValue('quality', i)}
        />
      </Card>

      <Card title="Points">
        <Slider
          label="Point size"
          min={1}
          max={16}
          step={1}
          value={cfg.pointSize}
          format={f0}
          onChange={(v) => setValue('pointSize', v)}
        />
      </Card>

      <Card title="Color">
        <Select
          label="Mode"
          ariaLabel="Color mode"
          options={['True Color', 'Elevation', 'Solid Color', 'Intensity', 'Classification']}
          value={cfg.colorMode}
          onChange={(i) => setValue('colorMode', i)}
        />
        {cfg.colorMode === 2 && (
          <ColorRow
            label="Solid color"
            value={cfg.solidColor}
            onChange={(c) => setValue('solidColor', c)}
          />
        )}
        <ColorRow
          label="Background"
          value={cfg.background}
          onChange={(c) => setValue('background', c)}
        />
      </Card>

      <Card title="Eye-dome lighting">
        <Toggle label="EDL" on={cfg.edl} onChange={(v) => setValue('edl', v)} />
        {cfg.edl && (
          <>
            <Slider
              label="Strength"
              min={0.1}
              max={5}
              step={0.1}
              value={cfg.edlStrength}
              format={f1}
              onChange={(v) => setValue('edlStrength', v)}
            />
            <Slider
              label="Radius"
              min={0.5}
              max={4}
              step={0.1}
              value={cfg.edlRadius}
              format={f1}
              onChange={(v) => setValue('edlRadius', v)}
            />
          </>
        )}
      </Card>

      <Card>
        <button
          type="button"
          className="collapse-btn"
          onClick={() => setAdvOpen((o) => !o)}
          aria-expanded={advOpen}
        >
          {advOpen ? '▾' : '▸'} Advanced
        </button>
        {advOpen && (
          <>
            <Slider
              label="LOD budget (SSE)"
              min={0.3}
              max={8}
              step={0.1}
              value={cfg.sse}
              format={f1}
              onChange={(v) => setValue('sse', v)}
            />
            <Slider
              label="GPU budget (MB)"
              min={128}
              max={8192}
              step={64}
              value={cfg.gpuBudget}
              format={f0}
              onChange={(v) => setValue('gpuBudget', v)}
            />
            <Slider
              label="Uploads / frame"
              min={1}
              max={256}
              step={1}
              value={cfg.uploads}
              format={f0}
              onChange={(v) => setValue('uploads', v)}
            />
            <Toggle label="Round points" on={cfg.round} onChange={(v) => setValue('round', v)} />
            <Toggle
              label="Distance attenuation"
              on={cfg.attenuate}
              onChange={(v) => setValue('attenuate', v)}
            />
          </>
        )}
      </Card>
      </>
      )}
    </div>
  );
}
