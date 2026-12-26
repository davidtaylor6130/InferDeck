import React, { useCallback, useEffect, useRef, useState } from 'react';
import { createVoice, deleteVoice, getVoices, speak, VOICE_CONSENT, type Voice, type VoiceModel } from '../api';
import { useFeedback } from '../components/Feedback';
import { IconAction } from '../components/IconAction';
import { Button, EmptyState, GroupHeader, GroupList, Notice, PageHeader, Segmented } from '../components/ui';
import { startRecording, type Recording } from '../recorder';
import { copyText, timeAgo } from '../utils';

const SCRIPT = 'The harbour was quiet when Martin arrived. Three boats rocked gently against the wall, and a fourth lay upside down on the shingle. He counted the ropes twice, because the first count had not matched the list.';
const MAX_SECONDS = 59;
const messageOf = (reason: unknown) => reason instanceof Error ? reason.message : String(reason);

export const VoicesPage: React.FC = () => {
  const { confirm, toast } = useFeedback();
  const [voices, setVoices] = useState<Voice[]>([]);
  const [models, setModels] = useState<VoiceModel[] | null>(null);
  const [error, setError] = useState('');
  const [sentence, setSentence] = useState('Right, I have checked your calendar. You are free after three.');
  const [playing, setPlaying] = useState<{ id: string; ready: boolean } | null>(null);
  const player = useRef<{ audio?: HTMLAudioElement; url?: string; request: AbortController } | null>(null);
  const refresh = useCallback(async () => {
    try { const body = await getVoices(); setVoices(body.data); setModels(body.models); setError(''); } catch (reason) { setError(messageOf(reason)); }
  }, []);
  const stop = useCallback(() => {
    player.current?.request.abort();
    player.current?.audio?.pause();
    if (player.current?.url) URL.revokeObjectURL(player.current.url);
    player.current = null;
    setPlaying(null);
  }, []);
  useEffect(() => { void refresh(); return stop; }, [refresh, stop]);
  const play = async (model: string, voice: string) => {
    stop();
    const current = { request: new AbortController() } as NonNullable<typeof player.current>;
    player.current = current;
    setPlaying({ id: voice, ready: false });
    try {
      const clip = await speak({ model, voice, input: sentence.trim() }, current.request.signal);
      if (player.current !== current) return;
      current.url = URL.createObjectURL(clip);
      current.audio = new Audio(current.url);
      current.audio.onended = stop;
      await current.audio.play();
      setPlaying({ id: voice, ready: true });
    } catch (reason) {
      if (player.current !== current) return;
      stop();
      toast('That voice could not be played', { tone: 'critical', detail: messageOf(reason) });
    }
  };
  const remove = async (voice: Voice) => {
    if (!await confirm({ title: `Delete ${voice.name}?`, detail: 'Apps that use this voice ID get an error from the next request on. This cannot be undone.', confirmLabel: 'Delete', destructive: true })) return;
    try { await deleteVoice(voice.id); toast(`${voice.name} deleted`); } catch (reason) { toast('The voice was not deleted', { tone: 'critical', detail: messageOf(reason) }); }
    await refresh();
  };
  const row = (model: string, id: string, name: string, note: string, voice?: Voice) => (
    <div key={id} className="flex items-center gap-x-3 px-3 py-2.5">
      <div className="min-w-0 flex-1">
        <p className="truncate text-sm text-text-primary">{name}</p>
        <p className="truncate text-xs text-text-muted">{playing?.id === id && !playing.ready ? 'Preparing the sentence' : <><span className="font-mono">{id}</span> · {note}</>}</p>
      </div>
      <div className="flex shrink-0">
        {playing?.id === id ? <IconAction icon="stop" label="Stop" onClick={stop} /> : <IconAction icon="play" label={`Play the test sentence as ${name}`} disabled={!sentence.trim()} onClick={() => { void play(model, id); }} />}
        <IconAction icon="copy" label="Copy the voice ID" onClick={() => { void copyText(id).then(ok => toast(ok ? 'Voice ID copied' : 'Copy did not work', { tone: ok ? 'good' : 'critical' })); }} />
        {voice && <IconAction icon="remove" danger label={`Delete ${name}`} onClick={() => { void remove(voice); }} />}
      </div>
    </div>
  );
  const cloner = models?.find(model => model.cloning);
  return (
    <div className="space-y-6">
      <PageHeader title="Voices" />
      {error && <Notice tone="critical" role="alert">Voices are unavailable: {error}</Notice>}
      {models?.length === 0 && <EmptyState title="No model with selectable voices" detail="Add a ZONOS3 model to use and create voices." />}
      {models && models.length > 0 && (
        <div className={`grid items-start gap-8 ${cloner ? 'lg:grid-cols-[minmax(0,1fr)_380px]' : ''}`}>
          <div className="space-y-6">
            {models.map(model => {
              const own = model === cloner ? voices : [];
              return (
                <section key={model.name}>
                  <GroupHeader title={`Voices for ${model.name}`} aside={`${own.length + 1}`} />
                  <GroupList>
                    {row(model.name, model.voice, model.voice, 'Built in')}
                    {own.map(voice => row(model.name, voice.id, voice.name, `Added ${timeAgo(voice.created_at * 1000)}`, voice))}
                  </GroupList>
                </section>
              );
            })}
            <label className="block text-sm font-semibold text-text-primary">Test sentence
              <input className="mt-1.5 h-10 w-full px-3 text-sm font-normal sm:h-9" value={sentence} maxLength={500} onChange={event => setSentence(event.target.value)} />
            </label>
          </div>
          {cloner && <AddVoice model={cloner.name} onAdded={async name => { await refresh(); toast(`${name} added`, { detail: 'Copy its ID to use it from an app.' }); }} />}
        </div>
      )}
    </div>
  );
};

interface Clip { blob: Blob; name: string; seconds: number }

function clipSeconds(blob: Blob): Promise<number> {
  return new Promise((resolve, reject) => {
    const url = URL.createObjectURL(blob);
    const probe = new Audio(url);
    probe.onloadedmetadata = () => { URL.revokeObjectURL(url); resolve(probe.duration); };
    probe.onerror = () => { URL.revokeObjectURL(url); reject(new Error('unreadable')); };
  });
}

const AddVoice: React.FC<{ model: string; onAdded: (name: string) => Promise<void> }> = ({ model, onAdded }) => {
  const [source, setSource] = useState('file');
  const [clip, setClip] = useState<Clip | null>(null);
  const [error, setError] = useState('');
  const [recording, setRecording] = useState(false);
  const [levels, setLevels] = useState<number[]>([]);
  const [name, setName] = useState('');
  const [agreed, setAgreed] = useState(false);
  const [busy, setBusy] = useState(false);
  const picker = useRef<HTMLInputElement>(null);
  const active = useRef<Recording | null>(null);
  const seconds = source === 'record' ? levels.length / 10 : clip?.seconds ?? 0;
  const drop = () => { active.current?.discard(); active.current = null; setRecording(false); setLevels([]); setClip(null); setError(''); };
  useEffect(() => () => active.current?.discard(), []);

  const choose = async (picked?: File) => {
    if (!picked) return;
    setError(''); setClip(null);
    if (!/\.(wav|mp3|flac)$/i.test(picked.name)) return setError(`${picked.name} is not a WAV, MP3 or FLAC file.`);
    if (picked.size > 10 * 1024 * 1024) return setError(`${picked.name} is larger than 10 MB. Use a shorter clip or an MP3.`);
    try {
      const length = await clipSeconds(picked);
      if (length < 5) return setError(`${picked.name} is ${length.toFixed(1)} seconds long. Use at least 5 seconds.`);
      if (length > 60) return setError(`${picked.name} is longer than 60 seconds. Use a shorter clip.`);
      setClip({ blob: picked, name: picked.name, seconds: length });
      setName(current => current || picked.name.replace(/\.[^.]+$/, ''));
    } catch { setError(`${picked.name} cannot be read.`); }
  };
  const record = async () => {
    drop();
    try {
      active.current = await startRecording(level => setLevels(current => [...current, level]));
      setRecording(true);
    } catch (reason) {
      setError(reason instanceof DOMException && reason.name === 'NotAllowedError' ? 'The browser blocked the microphone. Allow it for this page and try again.' : `The microphone did not start: ${messageOf(reason)}`);
    }
  };
  const finish = async () => {
    const current = active.current;
    active.current = null;
    setRecording(false);
    if (!current) return;
    try { setClip({ blob: await current.stop(), name: 'recording.wav', seconds: levels.length / 10 }); } catch (reason) { setError(`The recording could not be saved: ${messageOf(reason)}`); }
  };
  useEffect(() => { if (recording && levels.length >= MAX_SECONDS * 10) void finish(); }, [recording, levels.length]);

  const ready = clip !== null && clip.seconds >= 5 && !recording && name.trim() !== '' && agreed;
  const missing = recording ? 'Stop the recording to continue.' : !clip || clip.seconds < 5 ? (source === 'file' ? 'Choose a clip to continue.' : 'Record at least 5 seconds to continue.') : !name.trim() ? 'Give the voice a name.' : !agreed ? 'Tick the statement to continue.' : 'Takes about 10 seconds. The clip is not kept.';
  const add = async (event: React.FormEvent) => {
    event.preventDefault();
    if (!clip || !ready) return;
    setBusy(true); setError('');
    try {
      await createVoice({ model, name: name.trim(), clip: clip.blob, fileName: clip.name });
      await onAdded(name.trim());
      drop(); setName(''); setAgreed(false);
    } catch (reason) { setError(messageOf(reason)); }
    setBusy(false);
  };
  return (
    <form onSubmit={event => { void add(event); }} className="rounded-md border border-border-slate bg-panel-slate p-4" aria-label="Add a voice">
      <div className="flex items-center justify-between gap-3">
        <h2 className="text-sm font-semibold text-text-primary">Add a voice</h2>
        <Segmented aria-label="Clip source" value={source} onChange={next => { drop(); setSource(next); }} items={[{ id: 'file', label: 'File' }, { id: 'record', label: 'Record' }]} />
      </div>
      {source === 'file' ? (
        <div className="mt-4 rounded-md border border-dashed border-line-strong px-4 py-5 text-center" onDragOver={event => event.preventDefault()} onDrop={event => { event.preventDefault(); void choose(event.dataTransfer.files[0]); }}>
          <p className="break-words text-sm text-text-primary">{clip ? `${clip.name}, ${clip.seconds.toFixed(0)} seconds` : 'Drop a WAV, MP3 or FLAC here'}</p>
          <p className="mt-0.5 text-xs text-text-muted">5 to 60 seconds, one speaker, no music</p>
          <input ref={picker} type="file" accept=".wav,.mp3,.flac" className="hidden" onChange={event => { void choose(event.target.files?.[0]); event.target.value = ''; }} />
          <Button className="mt-3" onClick={() => picker.current?.click()}>{clip ? 'Choose another' : 'Choose file'}</Button>
        </div>
      ) : !window.isSecureContext ? (
        <Notice tone="warn" className="mt-4">Browsers only allow the microphone on a secure page. Open the dashboard on the InferDeck PC at localhost, or record a clip with your phone and choose the file.</Notice>
      ) : (
        <div className="mt-4">
          <p className="text-xs text-text-muted">Read this aloud</p>
          <p className="mt-1 text-base leading-6 text-text-primary">{SCRIPT}</p>
          <div className="mt-4 flex h-12 items-center gap-px" aria-hidden="true">{Array.from({ length: 80 }, (_, index) => { const level = levels[Math.max(0, levels.length - 80) + index]; return <span key={index} className={`flex-1 rounded-full ${level === undefined ? 'bg-card-highlight' : 'bg-queue-blue'}`} style={{ height: level === undefined ? '3px' : `${Math.max(6, level * 100)}%` }} />; })}</div>
          <div className="mt-2 flex items-center justify-between gap-3">
            <span className="tabular text-sm text-text-secondary" role="timer">{seconds.toFixed(1)} s {seconds >= 5 ? <span className="text-success-green">long enough</span> : <span className="text-text-muted">of at least 5 s</span>}</span>
            <Button tone={recording || clip ? 'neutral' : 'blue'} onClick={() => { void (recording ? finish() : record()); }}>{recording ? 'Stop' : clip ? 'Record again' : 'Record'}</Button>
          </div>
        </div>
      )}
      {error && <Notice tone="critical" role="alert" className="mt-3">{error}</Notice>}
      <label className="mt-4 block text-sm text-text-secondary">Name
        <input className="mt-1 h-10 w-full px-3 text-sm text-text-primary sm:h-9" value={name} maxLength={256} onChange={event => setName(event.target.value)} />
      </label>
      <label className="mt-4 flex cursor-pointer items-start gap-2.5 text-sm text-text-primary"><input type="checkbox" className="mt-0.5 h-4 w-4 shrink-0" checked={agreed} onChange={event => setAgreed(event.target.checked)} />{VOICE_CONSENT}</label>
      <Button type="submit" tone="blue" loading={busy} disabled={!ready} className="mt-4 w-full sm:min-h-10">{busy ? 'Creating the voice' : 'Add voice'}</Button>
      <p className="mt-2 text-xs text-text-muted">{missing}</p>
    </form>
  );
};
