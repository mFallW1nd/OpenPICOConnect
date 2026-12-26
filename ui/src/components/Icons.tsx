import type { ReactElement } from 'react';
import type { BoneSettingsState } from '../bridge/contract';
import { BONE_TOGGLE_DEFS } from '../domain/settings';

interface IconProps {
  size?: number;
  className?: string;
}

/**
 * Clean-room monochrome geometric visor brand emblem (ORIGINAL_UI_DESIGN_SPEC §6.1).
 * Uses `currentColor` — zero cyan gradient, zero smiley face.
 */
export function BrandLogoIcon({ size = 28, className }: IconProps): ReactElement {
  return (
    <svg
      width={size}
      height={size}
      viewBox="0 0 32 32"
      fill="none"
      className={className}
      aria-hidden="true"
    >
      <rect x="2" y="2" width="28" height="28" rx="8" fill="currentColor" />
      <path
        d="M8.5 11.5H23.5C25.16 11.5 26.5 12.84 26.5 14.5V17.4C26.5 19.06 25.16 20.4 23.5 20.4H19.4C18.55 20.4 17.78 19.95 17.34 19.22L16.85 18.42C16.46 17.78 15.54 17.78 15.15 18.42L14.66 19.22C14.22 19.95 13.45 20.4 12.6 20.4H8.5C6.84 20.4 5.5 19.06 5.5 17.4V14.5C5.5 12.84 6.84 11.5 8.5 11.5Z"
        fill="var(--sidebar-bg, #101319)"
      />
      <rect x="9.5" y="14.2" width="13" height="2.4" rx="1.2" fill="currentColor" opacity="0.22" />
    </svg>
  );
}

/** Monochrome `1.8px` thin-stroke PC monitor silhouette for Waiting Hero (§6.2). */
export function PcMonitorOutlineIcon({ size = 72, className }: IconProps): ReactElement {
  const height = Math.round((size * 56) / 72);
  return (
    <svg
      width={size}
      height={height}
      viewBox="0 0 72 56"
      fill="none"
      className={className}
      aria-hidden="true"
    >
      <rect x="6" y="6" width="60" height="38" rx="5.5" stroke="currentColor" strokeWidth="1.8" />
      <line
        x1="6.9"
        y1="38.5"
        x2="65.1"
        y2="38.5"
        stroke="currentColor"
        strokeWidth="1.4"
        opacity="0.32"
      />
      <path
        d="M29 44L27.5 51H44.5L43 44"
        stroke="currentColor"
        strokeWidth="1.8"
        strokeLinejoin="round"
      />
      <line
        x1="22"
        y1="51"
        x2="50"
        y2="51"
        stroke="currentColor"
        strokeWidth="1.8"
        strokeLinecap="round"
      />
    </svg>
  );
}

/** Monochrome `1.8px` thin-stroke pancake-visor headset silhouette for Waiting Hero (§6.2). */
export function HeadsetOutlineIcon({ size = 72, className }: IconProps): ReactElement {
  const height = Math.round((size * 44) / 72);
  return (
    <svg
      width={size}
      height={height}
      viewBox="0 0 72 44"
      fill="none"
      className={className}
      aria-hidden="true"
    >
      <path
        d="M14 14C14 10.13 17.13 7 21 7H51C54.87 7 58 10.13 58 14V25.5C58 29.37 54.87 32.5 51 32.5H43.2C41.55 32.5 40.06 31.55 39.36 30.06L38.3 27.8C37.46 26.02 34.54 26.02 33.7 27.8L32.64 30.06C31.94 31.55 30.45 32.5 28.8 32.5H21C17.13 32.5 14 29.37 14 25.5V14Z"
        stroke="currentColor"
        strokeWidth="1.8"
        strokeLinejoin="round"
      />
      <rect
        x="20"
        y="13"
        width="32"
        height="12"
        rx="6"
        stroke="currentColor"
        strokeWidth="1.5"
        opacity="0.45"
      />
      <path
        d="M14 19.5H7.5C6.12 19.5 5 20.62 5 22V23.5C5 24.88 6.12 26 7.5 26H14"
        stroke="currentColor"
        strokeWidth="1.8"
      />
      <path
        d="M58 19.5H64.5C65.88 19.5 67 20.62 67 22V23.5C67 24.88 65.88 26 64.5 26H58"
        stroke="currentColor"
        strokeWidth="1.8"
      />
    </svg>
  );
}

/**
 * Clean-room soft-shaded industrial ceramic/matte-white + glossy obsidian visor headset render (§6.3).
 * Floats unboxed on the Connected Dashboard with delicate grounding shadow.
 */
export function HeadsetIndustrialRender({ height = 96 }: { height?: number }): ReactElement {
  const width = Math.round((height * 164) / 96);
  return (
    <svg width={width} height={height} viewBox="0 0 164 96" fill="none" aria-hidden="true">
      <defs>
        <radialGradient id="hmdShadow" cx="50%" cy="50%" r="50%">
          <stop offset="0%" stopColor="#000000" stopOpacity="0.16" />
          <stop offset="100%" stopColor="#000000" stopOpacity="0" />
        </radialGradient>
        <linearGradient
          id="hmdShell"
          x1="82"
          y1="14"
          x2="82"
          y2="74"
          gradientUnits="userSpaceOnUse"
        >
          <stop offset="0%" stopColor="#FFFFFF" />
          <stop offset="58%" stopColor="#F2F4F7" />
          <stop offset="100%" stopColor="#D9DDE4" />
        </linearGradient>
        <linearGradient
          id="hmdStrap"
          x1="20"
          y1="34"
          x2="144"
          y2="34"
          gradientUnits="userSpaceOnUse"
        >
          <stop offset="0%" stopColor="#CFD4DC" />
          <stop offset="50%" stopColor="#E6E9EE" />
          <stop offset="100%" stopColor="#CFD4DC" />
        </linearGradient>
        <linearGradient
          id="hmdVisor"
          x1="36"
          y1="22"
          x2="128"
          y2="66"
          gradientUnits="userSpaceOnUse"
        >
          <stop offset="0%" stopColor="#2E323C" />
          <stop offset="52%" stopColor="#171A21" />
          <stop offset="100%" stopColor="#0D0F14" />
        </linearGradient>
        <linearGradient
          id="hmdSpecular"
          x1="44"
          y1="24"
          x2="96"
          y2="56"
          gradientUnits="userSpaceOnUse"
        >
          <stop offset="0%" stopColor="#FFFFFF" stopOpacity="0.28" />
          <stop offset="48%" stopColor="#FFFFFF" stopOpacity="0.06" />
          <stop offset="100%" stopColor="#FFFFFF" stopOpacity="0" />
        </linearGradient>
      </defs>

      {/* Grounding soft contact shadow */}
      <ellipse cx="82" cy="86" rx="54" ry="6.5" fill="url(#hmdShadow)" />

      {/* Rear halo strap hints */}
      <path
        d="M28 40C28 24 52 14 82 14C112 14 136 24 136 40"
        stroke="url(#hmdStrap)"
        strokeWidth="7"
        strokeLinecap="round"
      />
      <rect x="20" y="37" width="14" height="16" rx="6" fill="#DFE3EA" />
      <rect x="130" y="37" width="14" height="16" rx="6" fill="#DFE3EA" />

      {/* Main matte-ceramic housing */}
      <path
        d="M32 32C32 23.16 39.16 16 48 16H116C124.84 16 132 23.16 132 32V56C132 64.84 124.84 72 116 72H98.5C94.9 72 91.65 69.85 90.2 66.55L88.6 62.9C86.7 58.6 77.3 58.6 75.4 62.9L73.8 66.55C72.35 69.85 69.1 72 65.5 72H48C39.16 72 32 64.84 32 56V32Z"
        fill="url(#hmdShell)"
        stroke="rgba(0,0,0,0.08)"
        strokeWidth="1"
      />

      {/* Glossy obsidian front visor */}
      <path
        d="M39 34C39 27.92 43.92 23 50 23H114C120.08 23 125 27.92 125 34V52.5C125 58.58 120.08 63.5 114 63.5H98C94.9 63.5 92.1 61.6 90.95 58.7L89.7 55.6C87.7 50.6 76.3 50.6 74.3 55.6L73.05 58.7C71.9 61.6 69.1 63.5 66 63.5H50C43.92 63.5 39 58.58 39 52.5V34Z"
        fill="url(#hmdVisor)"
      />

      {/* Subtle diagonal glass reflection */}
      <path
        d="M46 25H94L68 61H50C44.5 61 41 57 41 52V33C41 28.5 43 26 46 25Z"
        fill="url(#hmdSpecular)"
      />

      {/* Twin subtle camera optics */}
      <circle
        cx="58"
        cy="43"
        r="4.2"
        fill="#0B0D12"
        stroke="rgba(255,255,255,0.16)"
        strokeWidth="1"
      />
      <circle
        cx="106"
        cy="43"
        r="4.2"
        fill="#0B0D12"
        stroke="rgba(255,255,255,0.16)"
        strokeWidth="1"
      />
      <circle cx="56.8" cy="41.8" r="1.1" fill="#FFFFFF" opacity="0.35" />
      <circle cx="104.8" cy="41.8" r="1.1" fill="#FFFFFF" opacity="0.35" />
    </svg>
  );
}

/** Clean-room soft-shaded industrial controller render (ringless ergonomic silhouette, §6.3). */
export function ControllerIndustrialRender({
  side = 'left',
  height = 78,
}: {
  side?: 'left' | 'right';
  height?: number;
}): ReactElement {
  const width = Math.round((height * 56) / 78);
  const mirror = side === 'right' ? 'translate(56 0) scale(-1 1)' : undefined;
  return (
    <svg width={width} height={height} viewBox="0 0 56 78" fill="none" aria-hidden="true">
      <defs>
        <radialGradient id={`ctrlShadow-${side}`} cx="50%" cy="50%" r="50%">
          <stop offset="0%" stopColor="#000000" stopOpacity="0.16" />
          <stop offset="100%" stopColor="#000000" stopOpacity="0" />
        </radialGradient>
        <linearGradient
          id={`ctrlBody-${side}`}
          x1="28"
          y1="8"
          x2="28"
          y2="68"
          gradientUnits="userSpaceOnUse"
        >
          <stop offset="0%" stopColor="#FFFFFF" />
          <stop offset="65%" stopColor="#ECEEF2" />
          <stop offset="100%" stopColor="#D6DAE2" />
        </linearGradient>
        <linearGradient
          id={`ctrlFace-${side}`}
          x1="16"
          y1="10"
          x2="40"
          y2="30"
          gradientUnits="userSpaceOnUse"
        >
          <stop offset="0%" stopColor="#2B2F39" />
          <stop offset="100%" stopColor="#14171E" />
        </linearGradient>
      </defs>

      <ellipse cx="28" cy="72" rx="16" ry="4" fill={`url(#ctrlShadow-${side})`} />

      <g transform={mirror}>
        {/* Sculpted matte-white handle */}
        <path
          d="M17 20C17 12.27 22.82 7 30 7C37.18 7 42 12.27 42 19.5C42 25.4 39.2 30.2 37.6 37.5L33.4 61.5C32.7 65.5 29.2 68.2 25.2 68.2H24.2C20.2 68.2 17.3 64.6 18 60.6L21.5 38.2C22 34.4 17 26.8 17 20Z"
          fill={`url(#ctrlBody-${side})`}
          stroke="rgba(0,0,0,0.08)"
          strokeWidth="1"
        />
        {/* Recessed matte-obsidian thumb faceplate */}
        <ellipse cx="30" cy="19.5" rx="10.2" ry="9.5" fill={`url(#ctrlFace-${side})`} />
        {/* Thumbstick + subtle micro-buttons */}
        <circle
          cx="28.5"
          cy="17.5"
          r="3.4"
          fill="#3B404D"
          stroke="rgba(255,255,255,0.18)"
          strokeWidth="0.9"
        />
        <circle cx="34.8" cy="21.2" r="1.4" fill="#6F7685" />
        <circle cx="31.5" cy="24.2" r="1.4" fill="#6F7685" />
      </g>
    </svg>
  );
}

/* ============================================================================
 * Uniform Monochrome 16px Navigation, Transport, Window & Utility Icons (§6.4)
 * ============================================================================ */

export function WindowMinimizeIcon({ size = 12 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 12 12" fill="none" aria-hidden="true">
      <line
        x1="2"
        y1="6"
        x2="10"
        y2="6"
        stroke="currentColor"
        strokeWidth="1.4"
        strokeLinecap="round"
      />
    </svg>
  );
}

export function WindowCloseIcon({ size = 12 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 12 12" fill="none" aria-hidden="true">
      <path
        d="M2.5 2.5L9.5 9.5M9.5 2.5L2.5 9.5"
        stroke="currentColor"
        strokeWidth="1.4"
        strokeLinecap="round"
      />
    </svg>
  );
}

export function ChevronDownIcon({ size = 14, className }: IconProps): ReactElement {
  return (
    <svg
      width={size}
      height={size}
      viewBox="0 0 16 16"
      fill="none"
      className={className}
      aria-hidden="true"
    >
      <path
        d="M4 6.25L8 10.25L12 6.25"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
    </svg>
  );
}

export function ChevronRightIcon({ size = 18, className }: IconProps): ReactElement {
  return (
    <svg
      width={size}
      height={size}
      viewBox="0 0 20 20"
      fill="none"
      className={className}
      aria-hidden="true"
    >
      <path
        d="M7.5 5L12.5 10L7.5 15"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
    </svg>
  );
}

export function CheckmarkIcon({ size = 16, className }: IconProps): ReactElement {
  return (
    <svg
      width={size}
      height={size}
      viewBox="0 0 18 18"
      fill="none"
      className={className}
      aria-hidden="true"
    >
      <path
        d="M4 9.3L7.4 12.7L14.2 5.8"
        stroke="currentColor"
        strokeWidth="1.9"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
    </svg>
  );
}

export function ResetIcon({ size = 17, className }: IconProps): ReactElement {
  return (
    <svg
      width={size}
      height={size}
      viewBox="0 0 20 20"
      fill="none"
      className={className}
      aria-hidden="true"
    >
      <path
        d="M4.5 9.5A5.5 5.5 0 1 1 6.1 13.4"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinecap="round"
      />
      <path
        d="M4.5 5.8V9.6H8.3"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
    </svg>
  );
}

export function UserAvatarIcon({ size = 14 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 16 16" fill="none" aria-hidden="true">
      <circle cx="8" cy="5.5" r="2.7" stroke="currentColor" strokeWidth="1.4" />
      <path
        d="M3.2 13.5C4.1 11.2 5.9 10.2 8 10.2C10.1 10.2 11.9 11.2 12.8 13.5"
        stroke="currentColor"
        strokeWidth="1.4"
        strokeLinecap="round"
      />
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
      <circle cx="10" cy="16.5" r="1.6" fill="currentColor" />
      <circle cx="6" cy="7" r="1.2" fill="currentColor" />
      <rect x="12.9" y="5.6" width="2.2" height="2.2" rx="0.5" fill="currentColor" />
    </svg>
  );
}

export function WifiIcon({ size = 16 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" aria-hidden="true">
      <path
        d="M3 7.5C6.8 4.2 13.2 4.2 17 7.5"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinecap="round"
      />
      <path
        d="M5.7 10.8C8.1 8.6 11.9 8.6 14.3 10.8"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinecap="round"
      />
      <path
        d="M8.3 13.9C9.3 13 10.7 13 11.7 13.9"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinecap="round"
      />
      <circle cx="10" cy="16.2" r="1.15" fill="currentColor" />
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

export function DeviceNavIcon({ size = 16 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" aria-hidden="true">
      <rect x="2.5" y="5.5" width="15" height="9" rx="4" stroke="currentColor" strokeWidth="1.6" />
      <circle cx="7.5" cy="10" r="1.1" fill="currentColor" />
      <circle cx="12.5" cy="10" r="1.1" fill="currentColor" />
    </svg>
  );
}

export function SettingsNavIcon({ size = 16 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" aria-hidden="true">
      <circle cx="10" cy="10" r="2.8" stroke="currentColor" strokeWidth="1.6" />
      <path
        d="M10 2.5V4.5M10 15.5V17.5M2.5 10H4.5M15.5 10H17.5M4.7 4.7L6.1 6.1M13.9 13.9L15.3 15.3M15.3 4.7L13.9 6.1M6.1 13.9L4.7 15.3"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinecap="round"
      />
    </svg>
  );
}

export function DiagnosticsNavIcon({ size = 16 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" aria-hidden="true">
      <path
        d="M3 10.5H6.5L8.5 5.5L11.5 14.5L13.5 10.5H17"
        stroke="currentColor"
        strokeWidth="1.6"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
    </svg>
  );
}

export function SupportNavIcon({ size = 16 }: IconProps): ReactElement {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" aria-hidden="true">
      <circle cx="10" cy="10" r="7.5" stroke="currentColor" strokeWidth="1.6" />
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
      <path
        d="M286 132C296 124 344 124 354 132L346 250C345 259 338 265 328 265H312C302 265 295 259 294 250L286 132Z"
        fill="rgba(255,255,255,0.05)"
        stroke="rgba(255,255,255,0.2)"
        strokeWidth="1.6"
      />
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
