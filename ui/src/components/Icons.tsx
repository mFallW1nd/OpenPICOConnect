import type { ReactElement } from 'react';
import type { BoneSettingsState } from '../bridge/contract';
import { BONE_TOGGLE_DEFS } from '../domain/settings';

interface IconProps {
  size?: number;
  className?: string;
}

/** Original open-source vector VR headset mark (zero copied proprietary assets). */
export function BrandLogoIcon({ size = 30 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 36 36" fill="none" aria-hidden="true">
      <rect width="36" height="36" rx="10" fill="url(#openpicoGrad)" />
      <rect x="6" y="11" width="24" height="14" rx="6" fill="#FFFFFF" />
      <circle cx="13.5" cy="18" r="2.8" fill="#182235" />
      <circle cx="22.5" cy="18" r="2.8" fill="#182235" />
      <path
        d="M16.5 20.5C17.4 19.6 18.6 19.6 19.5 20.5"
        stroke="#3D8BFF"
        strokeWidth="1.8"
        strokeLinecap="round"
      />
      <defs>
        <linearGradient
          id="openpicoGrad"
          x1="0"
          y1="0"
          x2="36"
          y2="36"
          gradientUnits="userSpaceOnUse"
        >
          <stop stopColor="#3D8BFF" />
          <stop offset="1" stopColor="#00C2FF" />
        </linearGradient>
      </defs>
    </svg>
  );
}

export function HeadsetIcon({ size = 68 }: IconProps): ReactElement {
  const height = Math.round(size * 0.64);
  return (
    <svg width={size} height={height} viewBox="0 0 72 46" fill="none" aria-hidden="true">
      <rect
        x="8"
        y="8"
        width="56"
        height="30"
        rx="13"
        stroke="currentColor"
        strokeWidth="2.8"
        fill="rgba(61,139,255,0.1)"
      />
      <path
        d="M22 38C25.5 31.5 46.5 31.5 50 38"
        stroke="currentColor"
        strokeWidth="2.4"
        strokeLinecap="round"
      />
      <rect x="18" y="16" width="36" height="10" rx="5" fill="currentColor" fillOpacity="0.16" />
      <circle cx="26" cy="21" r="2.5" fill="#3D8BFF" />
      <circle cx="46" cy="21" r="2.5" fill="#3D8BFF" />
    </svg>
  );
}

export function ControllerIcon({
  size = 44,
  side = 'left',
}: IconProps & { side?: 'left' | 'right' }): ReactElement {
  const transform = side === 'right' ? 'scale(-1, 1) translate(-48, 0)' : undefined;
  return (
    <svg width={size} height={size} viewBox="0 0 48 48" fill="none" aria-hidden="true">
      <g transform={transform}>
        <ellipse
          cx="22"
          cy="14"
          rx="11"
          ry="8"
          stroke="currentColor"
          strokeWidth="2.4"
          fill="rgba(61,139,255,0.08)"
        />
        <path
          d="M18 21L15 39C14.7 41.2 16.4 43 18.6 43H22.5C24.5 43 26.2 41.5 26.4 39.5L28 22"
          stroke="currentColor"
          strokeWidth="2.4"
          strokeLinecap="round"
        />
        <circle cx="22" cy="14" r="2.5" fill="#3D8BFF" />
      </g>
    </svg>
  );
}

export function PcMonitorIcon({ size = 64 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 64 64" fill="none" aria-hidden="true">
      <rect
        x="8"
        y="12"
        width="48"
        height="32"
        rx="6"
        stroke="currentColor"
        strokeWidth="2.6"
        fill="rgba(61,139,255,0.08)"
      />
      <path d="M24 52H40M32 44V52" stroke="currentColor" strokeWidth="2.6" strokeLinecap="round" />
      <path d="M18 28H46" stroke="#3D8BFF" strokeWidth="2.2" strokeLinecap="round" opacity="0.65" />
    </svg>
  );
}

export function UsbIcon({ size = 16 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" aria-hidden="true">
      <path
        d="M10 3V16M10 3L7.5 5.5M10 3L12.5 5.5M10 12L6 9.5V7.5M10 10.5L14 8.5V7"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
      <circle cx="10" cy="16.5" r="1.8" fill="currentColor" />
      <circle cx="6" cy="7" r="1.3" fill="currentColor" />
      <rect x="12.8" y="5.5" width="2.4" height="2.4" rx="0.5" fill="currentColor" />
    </svg>
  );
}

export function WifiIcon({ size = 16 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" aria-hidden="true">
      <path
        d="M3 7.5C6.8 4.2 13.2 4.2 17 7.5"
        stroke="currentColor"
        strokeWidth="1.7"
        strokeLinecap="round"
      />
      <path
        d="M5.7 10.8C8.1 8.6 11.9 8.6 14.3 10.8"
        stroke="currentColor"
        strokeWidth="1.7"
        strokeLinecap="round"
      />
      <path
        d="M8.3 13.9C9.3 13 10.7 13 11.7 13.9"
        stroke="currentColor"
        strokeWidth="1.7"
        strokeLinecap="round"
      />
      <circle cx="10" cy="16.2" r="1.2" fill="currentColor" />
    </svg>
  );
}

export function DisplayPortIcon({ size = 16 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" aria-hidden="true">
      <path
        d="M3 6H14.5L17 8.5V14H3V6Z"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinejoin="round"
      />
      <path d="M6.5 10H13.5" stroke="currentColor" strokeWidth="1.6" strokeLinecap="round" />
    </svg>
  );
}

export function DeviceNavIcon({ size = 18 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" aria-hidden="true">
      <rect x="2.5" y="5.5" width="15" height="9" rx="4" stroke="currentColor" strokeWidth="1.7" />
      <circle cx="7.5" cy="10" r="1.2" fill="currentColor" />
      <circle cx="12.5" cy="10" r="1.2" fill="currentColor" />
    </svg>
  );
}

export function SettingsNavIcon({ size = 18 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" aria-hidden="true">
      <circle cx="10" cy="10" r="3" stroke="currentColor" strokeWidth="1.7" />
      <path
        d="M10 2.5V4.5M10 15.5V17.5M2.5 10H4.5M15.5 10H17.5M4.7 4.7L6.1 6.1M13.9 13.9L15.3 15.3M15.3 4.7L13.9 6.1M6.1 13.9L4.7 15.3"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinecap="round"
      />
    </svg>
  );
}

export function DiagnosticsNavIcon({ size = 18 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" aria-hidden="true">
      <path
        d="M3 10.5H6.5L8.5 5.5L11.5 14.5L13.5 10.5H17"
        stroke="currentColor"
        strokeWidth="1.7"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
    </svg>
  );
}

export function SupportNavIcon({ size = 18 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" aria-hidden="true">
      <circle cx="10" cy="10" r="7.5" stroke="currentColor" strokeWidth="1.7" />
      <path
        d="M8 7.8C8 6.7 8.9 6 10 6C11.1 6 12 6.7 12 7.8C12 8.7 11.4 9.1 10.7 9.5C10.2 9.8 10 10.1 10 10.8"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinecap="round"
      />
      <circle cx="10" cy="13.5" r="1" fill="currentColor" />
    </svg>
  );
}

/** Original vector body silhouette + 14 interactive joint markers for Offscreen VR Overlay */
export function BodySilhouetteSvg({
  bones,
  hoveredId,
  isUltra,
}: {
  bones: BoneSettingsState;
  hoveredId: string | null;
  isUltra: boolean;
}): ReactElement {
  return (
    <svg className="bones-svg-layer" viewBox="0 0 640 524" fill="none" aria-hidden="true">
      {/* Head + Headset visor outline */}
      <circle
        cx="320"
        cy="96"
        r="22"
        fill="rgba(255,255,255,0.06)"
        stroke="rgba(255,255,255,0.22)"
        strokeWidth="1.6"
      />
      <rect
        x="303"
        y="88"
        width="34"
        height="13"
        rx="6"
        fill={isUltra ? 'rgba(0,255,194,0.22)' : 'rgba(61,139,255,0.22)'}
        stroke={isUltra ? '#00FFC2' : '#3D8BFF'}
        strokeWidth="1.4"
      />
      {/* Torso */}
      <path
        d="M286 132C296 124 344 124 354 132L346 250C345 259 338 265 328 265H312C302 265 295 259 294 250L286 132Z"
        fill="rgba(255,255,255,0.05)"
        stroke="rgba(255,255,255,0.2)"
        strokeWidth="1.6"
      />
      {/* Arms */}
      <path
        d="M286 142L275 198L269 246"
        stroke="rgba(255,255,255,0.22)"
        strokeWidth="12"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
      <path
        d="M354 142L365 198L371 246"
        stroke="rgba(255,255,255,0.22)"
        strokeWidth="12"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
      {/* Legs */}
      <path
        d="M304 260L298 314L295 392"
        stroke="rgba(255,255,255,0.22)"
        strokeWidth="14"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
      <path
        d="M336 260L342 314L345 392"
        stroke="rgba(255,255,255,0.22)"
        strokeWidth="14"
        strokeLinecap="round"
        strokeLinejoin="round"
      />

      {/* Dashed connectors + joint glow markers for all 8 cards / 14 bones */}
      {BONE_TOGGLE_DEFS.map((def) => {
        const active = def.bones.every((b) => bones[b] === 1);
        const hovered = hoveredId === def.id;
        const anchorX = def.side === 'left' ? def.cardLeft + 140 : def.cardLeft;
        const anchorY = def.cardTop + 40;
        const target = def.markers[0];
        return (
          <g key={def.id}>
            {target ? (
              <path
                d={`M ${anchorX} ${anchorY} L ${target.x} ${target.y}`}
                stroke={
                  hovered ? '#00FFC2' : active ? 'rgba(0,255,194,0.45)' : 'rgba(98,107,130,0.45)'
                }
                strokeWidth={hovered ? 1.8 : 1.2}
                strokeDasharray="4 4"
              />
            ) : null}
            {def.markers.map((marker, idx) => (
              <g key={`${def.id}-${idx}`}>
                <circle
                  cx={marker.x}
                  cy={marker.y}
                  r={hovered ? 10 : 8}
                  fill={active ? 'rgba(0,255,194,0.24)' : 'rgba(82,82,82,0.28)'}
                />
                <circle
                  cx={marker.x}
                  cy={marker.y}
                  r="4.5"
                  fill={active ? '#00FFC2' : '#525252'}
                  stroke={hovered ? '#FFFFFF' : active ? '#2DD6B7' : '#3D3D3D'}
                  strokeWidth="1.5"
                />
              </g>
            ))}
          </g>
        );
      })}
    </svg>
  );
}
