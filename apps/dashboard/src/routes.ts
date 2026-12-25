import { DASHBOARD_SECTIONS, type DashboardSection } from './dashboardSections';

export type GenerateKind = 'image' | 'music' | 'video' | 'decision';
export type SectionArea = 'models' | 'store' | 'usage' | 'health';
export type ModelTab = 'resources' | 'sampling' | 'pricing' | 'runtime' | 'optimize' | 'yaml';

export type Route =
  | { page: 'home' }
  | { page: 'requests' }
  | { page: 'settings' }
  | { page: 'post-training' }
  | { page: 'storage' }
  | { page: 'voices' }
  | { page: SectionArea; section: DashboardSection; repo?: string }
  | { page: 'model'; id: string; tab?: ModelTab }
  | { page: 'generate'; kind: GenerateKind };

export type NavId = 'home' | 'models' | 'generate' | 'requests' | 'usage' | 'health' | 'settings' | 'post-training';

export const NAV_ITEMS: ReadonlyArray<{ id: NavId; label: string; href: string }> = [
  { id: 'home', label: 'Home', href: '#home' },
  { id: 'models', label: 'Models', href: '#models/llm' },
  { id: 'generate', label: 'Generate', href: '#generate/image' },
  { id: 'requests', label: 'Requests', href: '#requests' },
  { id: 'usage', label: 'Usage', href: '#usage/llm' },
  { id: 'health', label: 'Health', href: '#health/llm' },
];

export const GENERATE_KINDS: ReadonlyArray<GenerateKind> = ['image', 'music', 'video', 'decision'];
const MODEL_TABS: ReadonlyArray<ModelTab> = ['resources', 'sampling', 'pricing', 'runtime', 'optimize', 'yaml'];

const LEGACY_AREA: Record<string, SectionArea | 'generate'> = {
  settings: 'models',
  operate: 'models',
  models: 'store',
  usage: 'usage',
  diagnostics: 'health',
  generate: 'generate',
};

const isSection = (value: string): value is DashboardSection =>
  (DASHBOARD_SECTIONS as ReadonlyArray<string>).includes(value);
const isKind = (value: string): value is GenerateKind =>
  (GENERATE_KINDS as ReadonlyArray<string>).includes(value);

/** Malformed escapes such as a bare % stay as typed instead of throwing. */
function decodeSegment(value: string): string {
  try { return decodeURIComponent(value); } catch { return value; }
}

export function parseRoute(hash: string): Route {
  const path = hash.replace(/^#\/?/, '');
  const [head = '', ...rest] = path.split('/');
  const tail = rest.join('/');
  if (head === 'requests' || head === 'settings' || head === 'post-training' || head === 'storage' || head === 'voices') return { page: head };
  if (head === 'overview') return { page: 'home' };
  if (head === 'system') return { page: 'health', section: 'llm' };
  if (head === 'store') {
    const [section = '', ...repo] = rest;
    const id = repo.length ? decodeSegment(repo.join('/')) : '';
    return id ? { page: 'store', section: isSection(section) ? section : 'llm', repo: id } : { page: 'store', section: isSection(section) ? section : 'llm' };
  }
  if (head === 'usage' || head === 'health' || head === 'models') {
    return { page: head, section: isSection(tail) ? tail : 'llm' };
  }
  if (head === 'generate') return { page: 'generate', kind: isKind(tail) ? tail : 'image' };
  if (head === 'image' && !tail) return { page: 'generate', kind: 'image' };
  if (head === 'music' && !tail) return { page: 'generate', kind: 'music' };
  if (head === 'model' && rest.length) {
    const tab = rest.length > 1 ? rest[rest.length - 1] : '';
    const id = decodeSegment(MODEL_TABS.includes(tab as ModelTab) ? rest.slice(0, -1).join('/') : tail);
    return { page: 'model', id, tab: MODEL_TABS.includes(tab as ModelTab) ? tab as ModelTab : undefined };
  }
  if (isSection(head) && LEGACY_AREA[tail]) {
    const area = LEGACY_AREA[tail];
    if (area === 'generate') return { page: 'generate', kind: isKind(head) ? head : 'image' };
    return { page: area, section: head };
  }
  return { page: 'home' };
}

export function routeHref(route: Route): string {
  if (route.page === 'model') return `#model/${encodeURIComponent(route.id)}${route.tab ? `/${route.tab}` : ''}`;
  if (route.page === 'generate') return `#generate/${route.kind}`;
  if ('section' in route) return `#${route.page}/${route.section}${route.repo ? `/${encodeURIComponent(route.repo)}` : ''}`;
  return `#${route.page}`;
}

export const storeHref = (section: DashboardSection, repo?: string) => routeHref({ page: 'store', section, repo });
export const modelHref = (id: string, tab?: ModelTab) => routeHref({ page: 'model', id, tab });

/** Identity of a page on screen. A store keeps its search while one of its repositories is open. */
export const pageKey = (route: Route) =>
  route.page === 'store' ? `store/${route.section}` : routeHref(route);

/** How deep a page sits, so navigation can push forward or slide back like a native stack. */
export function routeDepth(route: Route): number {
  if (route.page === 'model') return 1;
  if (route.page === 'store' && route.repo) return 2;
  if (route.page === 'store' || route.page === 'storage' || route.page === 'voices') return 1;
  return 0;
}

/**
 * Direction of a move along the section switch: 1 to a later tab, -1 to an earlier one,
 * 0 when the two routes are not sibling sections of the same page.
 */
export function sectionStep(previous: Route, next: Route): number {
  if (previous.page === 'generate' && next.page === 'generate') {
    return Math.sign(GENERATE_KINDS.indexOf(next.kind) - GENERATE_KINDS.indexOf(previous.kind));
  }
  if ('section' in previous && 'section' in next && previous.page === next.page && !previous.repo && !next.repo) {
    return Math.sign(DASHBOARD_SECTIONS.indexOf(next.section) - DASHBOARD_SECTIONS.indexOf(previous.section));
  }
  return 0;
}

/** A CSS-safe view-transition-name so a list item can morph into its detail page title. */
export const morphName = (kind: 'model' | 'repo', id: string) =>
  `${kind}-${id.toLowerCase().replace(/[^a-z0-9]+/g, '-').replace(/^-|-$/g, '')}`;

export function navIdForRoute(route: Route): NavId {
  if (route.page === 'store' || route.page === 'model' || route.page === 'storage' || route.page === 'voices') return 'models';
  return route.page;
}

export function routeTitle(route: Route): string {
  if (route.page === 'home') return 'Home';
  if (route.page === 'requests') return 'Requests';
  if (route.page === 'settings') return 'API Settings';
  if (route.page === 'post-training') return 'Post Training';
  if (route.page === 'storage') return 'Storage';
  if (route.page === 'voices') return 'Voices';
  if (route.page === 'model') return route.id;
  if (route.page === 'store') return 'Get models';
  if (route.page === 'generate') return 'Generate';
  return NAV_ITEMS.find(item => item.id === route.page)?.label ?? 'InferDeck';
}
