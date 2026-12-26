import React from 'react';
import { ArrowDownOnSquareIcon, CloudArrowUpIcon, ClipboardDocumentIcon, MinusCircleIcon, PlayIcon, StopIcon, TrashIcon, XMarkIcon } from '@heroicons/react/24/outline';
import { IconButton } from './ui';

const ICONS = {
  move: CloudArrowUpIcon, bringBack: ArrowDownOnSquareIcon, remove: TrashIcon, unregister: MinusCircleIcon, copy: ClipboardDocumentIcon,
  play: PlayIcon, stop: StopIcon, cancel: XMarkIcon,
};

/** A repeated row action as an icon. `label` names it for the tooltip and for screen readers. */
export const IconAction: React.FC<{ icon: keyof typeof ICONS; label: string; onClick: () => void; danger?: boolean; disabled?: boolean }> = ({ icon, label, onClick, danger, disabled }) => {
  const Icon = ICONS[icon];
  return <IconButton label={label} onClick={onClick} disabled={disabled} tone={danger ? 'danger' : 'neutral'}><Icon className="h-[18px] w-[18px]" aria-hidden="true" /></IconButton>;
};
