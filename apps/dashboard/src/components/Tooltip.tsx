import React, { cloneElement, useEffect, useId, useLayoutEffect, useRef, useState } from 'react';
import { createPortal } from 'react-dom';

type Handlers = Pick<React.HTMLAttributes<HTMLElement>, 'onPointerEnter' | 'onPointerLeave' | 'onPointerDown' | 'onFocus' | 'onBlur'> & { 'aria-describedby'?: string };

const useIsomorphicLayoutEffect = typeof window === 'undefined' ? useEffect : useLayoutEffect;

const Box: React.FC<{ anchor: DOMRect; id?: string; onDismiss: () => void; children: React.ReactNode }> = ({ anchor, id, onDismiss, children }) => {
  const [offset, setOffset] = useState<{ left: number; top: number } | null>(null);
  const box = useRef<HTMLDivElement>(null);
  const dismiss = useRef(onDismiss);
  dismiss.current = onDismiss;
  useEffect(() => {
    const onScroll = () => dismiss.current();
    const onKey = (event: KeyboardEvent) => { if (event.key === 'Escape') dismiss.current(); };
    window.addEventListener('scroll', onScroll, true);
    window.addEventListener('keydown', onKey);
    return () => { window.removeEventListener('scroll', onScroll, true); window.removeEventListener('keydown', onKey); };
  }, []);
  useIsomorphicLayoutEffect(() => {
    if (!box.current) return;
    const { width, height } = box.current.getBoundingClientRect();
    const left = Math.max(8, Math.min(anchor.left + anchor.width / 2 - width / 2, window.innerWidth - width - 8));
    setOffset({ left, top: anchor.top - height - 6 >= 8 ? anchor.top - height - 6 : anchor.bottom + 6 });
  }, [anchor]);
  return createPortal(
    <div ref={box} id={id} role="tooltip" style={offset ?? { left: 0, top: 0, visibility: 'hidden' }} className="pointer-events-none fixed z-[80] max-w-xs animate-fade-in break-words rounded-md border border-line-strong bg-panel-slate px-2.5 py-1.5 text-xs text-text-primary shadow-deck">
      {children}
    </div>,
    document.body,
  );
};

/** Text shown on hover or keyboard focus, in the dashboard's own style. The child must accept pointer and focus handlers. */
export const Tooltip: React.FC<{ content: React.ReactNode; delay?: number; children: React.ReactElement<Handlers> }> = ({ content, delay = 250, children }) => {
  const [anchor, setAnchor] = useState<DOMRect | null>(null);
  const timer = useRef<ReturnType<typeof setTimeout> | null>(null);
  const id = useId();
  const stop = () => { if (timer.current) clearTimeout(timer.current); timer.current = null; };
  const show = (element: HTMLElement, wait: number) => { stop(); timer.current = setTimeout(() => setAnchor(element.getBoundingClientRect()), wait); };
  const hide = () => { stop(); setAnchor(null); };
  useEffect(() => stop, []);
  return (
    <>
      {cloneElement(children, {
        onPointerEnter: event => { if (event.pointerType !== 'touch') show(event.currentTarget, delay); },
        onPointerLeave: hide,
        onPointerDown: hide,
        onFocus: event => { if (event.currentTarget.matches(':focus-visible')) show(event.currentTarget, 0); },
        onBlur: hide,
        'aria-describedby': anchor ? id : undefined,
      })}
      {anchor && <Box anchor={anchor} id={id} onDismiss={hide}>{content}</Box>}
    </>
  );
};

/**
 * Shows every plain `title` attribute in the same style, so no page needs its own code for it.
 * The attribute is taken away while the pointer is over the element, or the browser would draw its own box too.
 */
export const TitleTooltips: React.FC = () => {
  const [tip, setTip] = useState<{ anchor: DOMRect; text: string } | null>(null);
  useEffect(() => {
    let held: { element: Element; text: string } | null = null;
    let timer: ReturnType<typeof setTimeout> | undefined;
    const release = () => {
      clearTimeout(timer);
      if (held && !held.element.hasAttribute('title')) held.element.setAttribute('title', held.text);
      held = null;
      setTip(null);
    };
    const over = (event: PointerEvent) => {
      if (event.pointerType === 'touch' || !(event.target instanceof Element)) return;
      if (held?.element.contains(event.target)) return;
      release();
      const element = event.target.closest('[title]');
      const text = element?.getAttribute('title');
      if (!element || !text) return;
      held = { element, text };
      element.removeAttribute('title');
      timer = setTimeout(() => { if (element.isConnected) setTip({ anchor: element.getBoundingClientRect(), text }); }, 250);
    };
    document.addEventListener('pointerover', over);
    document.addEventListener('pointerdown', release);
    document.documentElement.addEventListener('pointerleave', release);
    return () => {
      release();
      document.removeEventListener('pointerover', over);
      document.removeEventListener('pointerdown', release);
      document.documentElement.removeEventListener('pointerleave', release);
    };
  }, []);
  return tip && <Box anchor={tip.anchor} onDismiss={() => setTip(null)}>{tip.text}</Box>;
};
