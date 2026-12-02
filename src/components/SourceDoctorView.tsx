import React, { useEffect, useState } from 'react';
import { FileText, Folder, Terminal, RefreshCw } from 'lucide-react';

interface RepoNode {
  name: string;
  path: string;
  kind: 'file' | 'dir';
  sizeBytes?: number;
  children?: RepoNode[];
}

interface HostProbeResult {
  platform: string;
  arch: string;
  kgslAccessible: boolean;
  renderNodeAccessible: boolean;
  ashmemAccessible: boolean;
  doctorExitCode: number | null;
  doctorOutput: string;
}

interface SourceDoctorViewProps {
  initialFilePath?: string | null;
}

export const SourceDoctorView: React.FC<SourceDoctorViewProps> = ({ initialFilePath }) => {
  const [tree, setTree] = useState<RepoNode[]>([]);
  const [treeError, setTreeError] = useState<string | null>(null);
  const [selectedPath, setSelectedPath] = useState<string>(
    initialFilePath || 'docs/ARCHITECTURE.md'
  );
  const [fileContent, setFileContent] = useState<string>('');
  const [loadingFile, setLoadingFile] = useState<boolean>(false);
  const [fileError, setFileError] = useState<string | null>(null);

  const [probe, setProbe] = useState<HostProbeResult | null>(null);
  const [probing, setProbing] = useState<boolean>(false);

  useEffect(() => {
    if (initialFilePath) {
      setSelectedPath(initialFilePath);
    }
  }, [initialFilePath]);

  useEffect(() => {
    fetch('/api/repo/tree')
      .then((res) => {
        if (!res.ok) throw new Error(`HTTP ${res.status}`);
        return res.json();
      })
      .then((data) => {
        setTree(Array.isArray(data.tree) ? data.tree : []);
        setTreeError(null);
      })
      .catch((err) => setTreeError(String(err)));
  }, []);

  useEffect(() => {
    if (!selectedPath) return;
    setLoadingFile(true);
    setFileError(null);
    fetch(`/api/repo/file?path=${encodeURIComponent(selectedPath)}`)
      .then((res) => {
        if (!res.ok) throw new Error(`HTTP ${res.status}`);
        return res.json();
      })
      .then((data) => {
        setFileContent(typeof data.content === 'string' ? data.content : '');
      })
      .catch((err) => {
        setFileError(String(err));
        setFileContent('');
      })
      .finally(() => setLoadingFile(false));
  }, [selectedPath]);

  const runProbe = () => {
    setProbing(true);
    fetch('/api/host-probe')
      .then((res) => res.json())
      .then((data) => setProbe(data))
      .catch(() => {})
      .finally(() => setProbing(false));
  };

  useEffect(() => {
    runProbe();
  }, []);

  const renderNodes = (nodes: RepoNode[], depth = 0): React.ReactNode => {
    return nodes.map((node) => {
      if (node.kind === 'dir') {
        return (
          <div key={node.path}>
            <div
              className="flex items-center gap-1.5 py-1 text-xs font-semibold text-slate-700"
              style={{ paddingLeft: `${depth * 12}px` }}
            >
              <Folder className="w-3.5 h-3.5 text-slate-400 shrink-0" />
              <span className="truncate">{node.name}</span>
            </div>
            {node.children && renderNodes(node.children, depth + 1)}
          </div>
        );
      }

      const active = selectedPath === node.path;
      return (
        <button
          key={node.path}
          type="button"
          onClick={() => setSelectedPath(node.path)}
          className={`w-full flex items-center justify-between gap-2 py-1 pr-2 rounded text-left text-xs transition-colors ${
            active
              ? 'bg-blue-50 text-blue-800 font-semibold'
              : 'text-slate-600 hover:bg-slate-100 hover:text-slate-900'
          }`}
          style={{ paddingLeft: `${depth * 12 + 4}px` }}
        >
          <span className="flex items-center gap-1.5 min-w-0">
            <FileText className="w-3.5 h-3.5 shrink-0 text-slate-400" />
            <span className="truncate font-mono">{node.name}</span>
          </span>
        </button>
      );
    });
  };

  return (
    <div className="space-y-6">
      {/* Live Host Probe & Doctor Section */}
      <section className="bg-white border border-slate-200 rounded-lg p-6 space-y-4">
        <div className="flex flex-wrap items-center justify-between gap-3">
          <div>
            <h1 className="text-xl font-semibold text-slate-900">
              Native Source Inspector &amp; Host Environment Probe
            </h1>
            <p className="mt-1 text-sm text-slate-600">
              Live output from the compiled C11 <code className="font-mono text-xs">termux-waycomp doctor</code> binary in this container, alongside the full native codebase.
            </p>
          </div>
          <button
            type="button"
            onClick={runProbe}
            disabled={probing}
            className="inline-flex items-center gap-2 px-3.5 py-2 text-xs font-medium bg-slate-900 text-white rounded-lg hover:bg-slate-800 disabled:opacity-60 transition-colors whitespace-nowrap shrink-0"
          >
            <RefreshCw className={`w-3.5 h-3.5 ${probing ? 'animate-spin' : ''}`} />
            <span>Re-run Doctor Probe</span>
          </button>
        </div>

        <div className="bg-slate-950 text-slate-100 rounded-lg p-4 font-mono text-xs overflow-x-auto">
          <div className="flex items-center gap-2 text-slate-400 mb-2 pb-2 border-b border-slate-800">
            <Terminal className="w-3.5 h-3.5" />
            <span>
              termux-waycomp doctor · host={probe?.platform ?? '...'} / {probe?.arch ?? '...'} · exit=
              {probe?.doctorExitCode ?? 'n/a'}
            </span>
          </div>
          <pre className="whitespace-pre leading-relaxed" data-testid="doctor-output">
            {probe?.doctorOutput || 'Running probe...'}
          </pre>
        </div>
      </section>

      {/* Repository File Tree & Code Viewer */}
      <section className="bg-white border border-slate-200 rounded-lg overflow-hidden">
        <div className="grid grid-cols-1 lg:grid-cols-12 min-h-[520px]">
          <div className="lg:col-span-4 border-b lg:border-b-0 lg:border-r border-slate-200 p-4 max-h-[560px] overflow-y-auto">
            <div className="text-xs font-semibold text-slate-700 mb-3">
              Repository Files (docs · termux-waycomp · android)
            </div>
            {treeError ? (
              <div className="text-xs text-red-700">Failed to load tree: {treeError}</div>
            ) : tree.length === 0 ? (
              <div className="text-xs text-slate-500">Loading repository tree...</div>
            ) : (
              <div className="space-y-0.5">{renderNodes(tree)}</div>
            )}
          </div>

          <div className="lg:col-span-8 flex flex-col min-w-0">
            <div className="px-4 py-3 border-b border-slate-200 bg-slate-50 flex items-center justify-between gap-4">
              <span className="font-mono text-xs font-semibold text-slate-800 truncate" data-testid="selected-file-path">
                {selectedPath}
              </span>
              <span className="text-xs text-slate-500 whitespace-nowrap shrink-0">
                {loadingFile ? 'Loading...' : `${fileContent.split('\n').length} lines`}
              </span>
            </div>

            <div className="p-4 overflow-auto max-h-[520px] flex-1 bg-white">
              {fileError ? (
                <div className="text-sm text-red-700">Error loading file: {fileError}</div>
              ) : (
                <pre className="font-mono text-xs leading-relaxed text-slate-800 whitespace-pre">
                  {fileContent}
                </pre>
              )}
            </div>
          </div>
        </div>
      </section>
    </div>
  );
};
