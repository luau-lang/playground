/**
 * Luau WASM Module Loader and Runner
 * 
 * Uses two Web Workers:
 * - Analysis worker (long-lived): LSP, bytecode, type checking - always responsive
 * - Execution worker (on-demand): code execution - can be terminated for infinite loops
 */

import { appendOutput, clearOutput, setRunning, setExecutionTime, getActiveFileContent, activeFile, getAllFiles } from '$lib/stores/playground';
import { settings, type LuauMode, type PlaygroundSettings, type SolverMode } from '$lib/stores/settings';
import { get } from 'svelte/store';
import type { 
  ExecuteResult, 
  LuauDiagnostic,
  LuauCompletion,
  LuauFlagRecord
} from './types';
import { luauFlags, luauLints } from './shared-data';
import type { WorkerRequest, WorkerResponse } from './luau.worker';
import LuauWorker from './luau.worker?worker';

declare const __wasmPromises: { luau: Promise<ArrayBuffer> } | undefined;

// Error messages for termination
const STOPPED_ERROR = 'Execution stopped';
const CANCELLED_ERROR = 'Cancelled';
const ROBLOX_PC_STUDIO_FLAGS_URL = 'https://clientsettingscdn.roblox.com/v1/settings/application?applicationName=PCStudioApp';
const ROBLOX_FAST_FLAG_KINDS = ['FFlag', 'FInt', 'DFFlag', 'DFInt'] as const;

// Convert LuauMode to numeric value for WASM
const modeToNum = (mode: LuauMode): number =>
  mode === 'strict' ? 1 : mode === 'nocheck' ? 2 : 0;

// Serialize a FlagRecord as a newline-delimited "Key=Value" formatted string for WASM
function serializeFlagRecord(source: LuauFlagRecord) {
  const result: string[] = [];
  for (const [name, value] of Object.entries(source)) {
    result.push(`${name}=${value}`);
  }
  return result.join('\n');
}

async function fetchRobloxStudioFlagPayload(): Promise<Record<string, string>> {
  const response = await fetch(ROBLOX_PC_STUDIO_FLAGS_URL);
  if (!response.ok) {
    throw new Error(`HTTP Error ${response.status} "${response.statusText}"`);
  }

  const { applicationSettings } = await response.json() as { applicationSettings?: Record<string, string> };
  if (typeof applicationSettings !== 'object') {
    throw new Error(`Expected 'applicationSettings' from payload to be an "object" but got "${typeof applicationSettings}"`);
  }

  return applicationSettings;
}

function overloadFlagRecordWithRobloxStudioFlagPayload(target: LuauFlagRecord, payload: Record<string, string>) {
  for (const [name, value] of Object.entries(payload)) {
    for (const kind of ROBLOX_FAST_FLAG_KINDS) {
      if (name.startsWith(`${kind}Luau`)) {
        // Strip flag kind prefix
        let flagName = name.slice(kind.length);

        if (!Object.hasOwn(target, flagName)) {
          // Try to see if the flag name is valid without a number suffix, which usually indicates the flag version
          flagName = name.replace(/\d+$/, '');
          if (!Object.hasOwn(target, flagName)) break;
        }

        const primitive = value === 'True' ? true : value === 'False' ? false : parseInt(value, 10);
        target[flagName] = primitive;

        break;
      }
    }
  }
}

// Compiled WASM module - shared with workers to avoid recompilation
// WebAssembly.Module is structured-clonable, so workers get the same compiled code
let compiledWasmModule: WebAssembly.Module | null = null;
let wasmModuleLoading: Promise<WebAssembly.Module> | null = null;

/**
 * Get the compiled WASM module, using preloaded promise from index.html or fetching once.
 * WebAssembly.Module is structured-clonable and can be sent to workers without copying
 * the entire compiled code - workers can instantiate directly from the shared module.
 */
async function getCompiledWasmModule(): Promise<WebAssembly.Module> {
  if (!compiledWasmModule) {
    if (!wasmModuleLoading) {
      wasmModuleLoading = (async () => {
        let buffer: ArrayBuffer;
        if (typeof __wasmPromises !== 'undefined') {
          buffer = await __wasmPromises.luau;
        } else {
          const baseUrl = new URL('./', document.baseURI).href.replace(/\/$/, '');
          buffer = await fetch(`${baseUrl}/wasm/luau.wasm`).then(r => r.arrayBuffer());
        }
        // Compile once - the compiled module can be shared with workers
        compiledWasmModule = await WebAssembly.compile(buffer);
        return compiledWasmModule;
      })();
    }
    await wasmModuleLoading;
  }
  return compiledWasmModule!;
}

// ============================================================================
// Worker Manager - Encapsulates worker lifecycle and request handling
// ============================================================================

interface WorkerManager {
  worker: Worker | null;
  ready: boolean;
  readyPromise: Promise<void> | null;
  pendingRequests: Map<string, {
    resolve: (value: WorkerResponse) => void;
    reject: (error: Error) => void;
  }>;
  requestIdCounter: number;
}

function createWorkerManager(): WorkerManager {
  return {
    worker: null,
    ready: false,
    readyPromise: null,
    pendingRequests: new Map(),
    requestIdCounter: 0,
  };
}

function setupWorkerHandlers(manager: WorkerManager, name: string): void {
  if (!manager.worker) return;
  
  manager.worker.onmessage = (e: MessageEvent<WorkerResponse & { requestId: string }>) => {
    const { requestId, ...response } = e.data;
    
    const pending = manager.pendingRequests.get(requestId);
    if (pending) {
      manager.pendingRequests.delete(requestId);
      if (response.type === 'error') {
        pending.reject(new Error(response.error));
      } else {
        pending.resolve(response);
      }
    }
  };
  
  manager.worker.onerror = (e) => {
    console.error(`[Luau ${name}] Worker error:`, e);
    // Reset state so future requests trigger a new worker
    terminateWorker(manager, 'Worker error');
  };
}

function rejectAllPending(manager: WorkerManager, error: Error): void {
  for (const { reject } of manager.pendingRequests.values()) {
    reject(error);
  }
  manager.pendingRequests.clear();
}

async function initializeWorker(manager: WorkerManager, wasmModule: WebAssembly.Module): Promise<void> {
  const requestId = `init_${manager.requestIdCounter++}`;
  
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      manager.pendingRequests.delete(requestId);
      reject(new Error('Worker initialization timeout'));
    }, 10000);
    
    manager.pendingRequests.set(requestId, {
      resolve: () => {
        clearTimeout(timer);
        resolve();
      },
      reject: (err) => {
        clearTimeout(timer);
        reject(err);
      },
    });
    
    manager.worker!.postMessage(
      { type: 'init', wasmModule, requestId } satisfies WorkerRequest & { requestId: string }
    );
  });
}

// Type mapping from request type to response type
type ResponseForRequest<T extends WorkerRequest['type']> = Extract<WorkerResponse, { type: T }>;

async function sendToWorker<K extends WorkerRequest['type']>(
  manager: WorkerManager,
  type: K,
  params: Omit<Extract<WorkerRequest, { type: K }>, 'type'>
): Promise<ResponseForRequest<K>> {
  if (!manager.worker || !manager.ready) {
    throw new Error('Worker not ready');
  }
  
  const requestId = `req_${manager.requestIdCounter++}`;
  const request = { type, ...params } as WorkerRequest;
  
  return new Promise((resolve, reject) => {
    manager.pendingRequests.set(requestId, { 
      resolve: resolve as (value: WorkerResponse) => void, 
      reject 
    });
    manager.worker!.postMessage({ ...request, requestId });
  });
}

function terminateWorker(manager: WorkerManager, errorMessage: string = STOPPED_ERROR): void {
  manager.readyPromise = null;
  manager.ready = false;
  
  if (manager.worker) {
    manager.worker.terminate();
    manager.worker = null;
  }
  
  rejectAllPending(manager, new Error(errorMessage));
}

// ============================================================================
// Shared Worker Loading
// ============================================================================

async function loadWorker(
  manager: WorkerManager,
  name: string,
  options?: { 
    checkTerminated?: boolean;
    postInit?: () => Promise<void>;
    onError?: (reason: Error) => void;
  }
): Promise<void> {
  if (manager.ready && manager.worker) {
    return;
  }

  if (manager.readyPromise) {
    return manager.readyPromise;
  }

  const { checkTerminated = false, postInit, onError } = options ?? {};

  manager.readyPromise = (async () => {
    try {
      const modulePromise = getCompiledWasmModule();
      manager.worker = new LuauWorker();
      setupWorkerHandlers(manager, name);
      
      const wasmModule = await modulePromise;
      
      if (checkTerminated && !manager.worker) {
        throw new Error(STOPPED_ERROR);
      }
      
      await initializeWorker(manager, wasmModule);
      
      if (checkTerminated && !manager.worker) {
        throw new Error(STOPPED_ERROR);
      }
      
      manager.ready = true;
      
      await postInit?.();
    } catch (error) {
      manager.readyPromise = null;
      manager.ready = false;

      const toThrow = (error instanceof Error && error.message === STOPPED_ERROR) ? error
        : new Error(`Failed to load ${name.toLowerCase()} worker`, { cause: error });

      onError?.(toThrow);

      throw toThrow;
    }
  })();

  return manager.readyPromise;
}

// ============================================================================
// Analysis Worker - Long-lived for LSP, bytecode, type checking
// ============================================================================

const analysis = createWorkerManager();

async function loadAnalysisWorker(): Promise<void> {
  const robloxStudioFlagPayload = fetchRobloxStudioFlagPayload()
    .catch((err) => {
      console.warn(`[Luau] Failed to fetch Roblox Studio Luau flags: ${err}`);
      return {};
    });

  return loadWorker(analysis, 'Analysis', {
    postInit: async () => {
      // Resolve lints promise
      const getLintsResponse = await sendToWorker(analysis, 'getLints', {});
      const allLints = getLintsResponse.result.lints;

      luauLints.resolve(allLints);

      // Resolve flags promise
      const getFFlagsResponse = await sendToWorker(analysis, 'getFFlags', {});
      const allFlags = getFFlagsResponse.result.flags;

      // Overload flag defaults with ones fetched from the current Roblox Studio client settings
      overloadFlagRecordWithRobloxStudioFlagPayload(allFlags, await robloxStudioFlagPayload);

      luauFlags.resolve(allFlags);

      // Apply settings and hook to settings changes
      const currentSettings = get(settings);
      const currentLints = currentSettings.lints === 'all' ? allLints.map(v => v.code) : currentSettings.lints;
      const currentFlags = { ...allFlags, ...currentSettings.overloadedFlags };

      await sendToWorker(analysis, 'setFFlags', { serializedFlags: serializeFlagRecord(currentFlags) });
      await sendToWorker(analysis, 'setMode', { mode: modeToNum(currentSettings.mode) });
      await sendToWorker(analysis, 'setSolver', { isNew: currentSettings.solver === 'new' });
      await sendToWorker(analysis, 'setLints', { serializedLints: currentLints.join(',') });
      initSettingsSync();
    },
    onError: (err: Error) => {
      // Reject getter promises to display loading errors
      luauLints.reject(`${err.message}: "${err.cause ?? 'Undefined cause'}"`);
      luauFlags.reject(`${err.message}: "${err.cause ?? 'Undefined cause'}"`);
    }
  });
}

async function sendAnalysisRequest<K extends WorkerRequest['type']>(
  type: K,
  params: Omit<Extract<WorkerRequest, { type: K }>, 'type'>
): Promise<ResponseForRequest<K>> {
  await loadAnalysisWorker();
  return sendToWorker(analysis, type, params);
}

async function syncAnalysisSources(): Promise<void> {
  const allFiles = getAllFiles();
  await sendAnalysisRequest('registerSources', { sources: allFiles });
}

// ============================================================================
// Execution Worker - On-demand for code execution (can be terminated)
// ============================================================================

const execution = createWorkerManager();

async function loadExecutionWorker(): Promise<void> {
  return loadWorker(execution, 'Execution', {
    checkTerminated: true,
    postInit: async () => {
      // The 'allFlags' promise is resolved during the analysis workers initialization
      // This is permissible due to the analysis worker being loaded on-mount and the execution worker being on-demand
      // Refer to 'loadAnalysisWorker' if necessary
      let allFlags: LuauFlagRecord = {};
      try {
        allFlags = await luauFlags.promise;
      } catch {
        // Ignore flag fetch errors
      }

      const currentSettings = get(settings);
      const currentFlags = { ...allFlags, ...currentSettings.overloadedFlags };

      await sendToWorker(execution, 'setFFlags', { serializedFlags: serializeFlagRecord(currentFlags) });
      await sendToWorker(execution, 'setMode', { mode: modeToNum(currentSettings.mode) });
    }
  });
}

async function sendExecutionRequest<K extends WorkerRequest['type']>(
  type: K,
  params: Omit<Extract<WorkerRequest, { type: K }>, 'type'>
): Promise<ResponseForRequest<K>> {
  await loadExecutionWorker();
  
  if (!execution.worker) {
    throw new Error(STOPPED_ERROR);
  }
  
  return sendToWorker(execution, type, params);
}

// ============================================================================
// Public API
// ============================================================================

/**
 * Load/initialize the Luau WASM workers.
 * Starts the analysis worker (long-lived).
 */
export async function loadLuauWasm(): Promise<void> {
  await loadAnalysisWorker();
}

/**
 * Stop any running execution by terminating the execution worker.
 * The analysis worker stays alive for LSP/bytecode operations.
 */
export function stopExecution(): void {
  if (!execution.worker && !execution.readyPromise) {
    return; // Nothing to stop
  }
  
  terminateWorker(execution);
  setRunning(false);
  appendOutput({ type: 'warn', text: STOPPED_ERROR });
}

/**
 * Execute Luau code using the execution worker.
 */
export async function executeCode(code: string): Promise<{ result: ExecuteResult; elapsed: number }> {
  try {
    const response = await sendExecutionRequest('execute', { code });
    return { result: response.result, elapsed: response.elapsed };
  } catch (error) {
    // Silently handle stopped/cancelled - no error to report
    if (error instanceof Error && (error.message === STOPPED_ERROR || error.message === CANCELLED_ERROR)) {
      return { result: { success: false, output: '', error: undefined }, elapsed: 0 };
    }
    
    const errorMsg = error instanceof Error ? error.message : String(error);
    return {
      result: { success: false, output: '', error: errorMsg },
      elapsed: 0,
    };
  }
}

/**
 * Get diagnostics for code using the analysis worker.
 */
export async function getDiagnostics(code: string): Promise<{ diagnostics: LuauDiagnostic[]; elapsed: number }> {
  try {
    await syncAnalysisSources();
    
    const response = await sendAnalysisRequest('getDiagnostics', { code });
    const diagnostics = response.result.diagnostics.filter((diag) => !diag.moduleName || diag.moduleName === 'main');
    return { diagnostics, elapsed: response.elapsed };
  } catch (error) {
    console.error('[Luau] Diagnostics error:', error);
    return { diagnostics: [], elapsed: 0 };
  }
}

/**
 * Get autocomplete suggestions using the analysis worker.
 */
export async function getAutocomplete(code: string, line: number, col: number): Promise<LuauCompletion[]> {
  try {
    await syncAnalysisSources();
    const response = await sendAnalysisRequest('autocomplete', { code, line, col });
    return response.result.items;
  } catch (error) {
    console.error('[Luau] Autocomplete error:', error);
    return [];
  }
}

/**
 * Get hover information using the analysis worker.
 */
export async function getHover(code: string, line: number, col: number): Promise<string | null> {
  try {
    await syncAnalysisSources();
    const response = await sendAnalysisRequest('hover', { code, line, col });
    return response.result.content;
  } catch (error) {
    console.error('[Luau] Hover error:', error);
    return null;
  }
}

/**
 * Get list of available modules for autocomplete.
 */
export async function getAvailableModules(): Promise<string[]> {
  try {
    await syncAnalysisSources();
    const response = await sendAnalysisRequest('getModules', {});
    return response.result.modules;
  } catch (error) {
    console.error('[Luau] Failed to get modules:', error);
    return [];
  }
}

/**
 * Set the type checking mode on the analysis worker.
 */
export async function setLuauMode(mode: LuauMode): Promise<void> {
  try {
    await sendAnalysisRequest('setMode', { mode: modeToNum(mode) });
    // Also update execution worker if it's running
    if (execution.ready) {
      await sendToWorker(execution, 'setMode', { mode: modeToNum(mode) });
    }
  } catch (error) {
    console.error('[Luau] Failed to set mode:', error);
  }
}

/**
 * Set the solver mode on the analysis worker.
 */
export async function setLuauSolver(solver: SolverMode): Promise<void> {
  try {
    await sendAnalysisRequest('setSolver', { isNew: solver === 'new' });
    // Also update execution worker if it's running
    if (execution.ready) {
      await sendToWorker(execution, 'setSolver', { isNew: solver === 'new' });
    }
  } catch (error) {
    console.error('[Luau] Failed to set solver:', error);
  }
}

/**
 * Set enabled lints on the analysis worker.
 */
export async function setLints(lints: string): Promise<void> {
  try {
    await sendAnalysisRequest('setLints', { serializedLints: lints });
  } catch(error) {
    console.error('[Luau] Failed to set enabled lints:', error);
  }
}

/**
 * Set flags on the analysis worker, and the execution worker if it's ready.
 */
export async function setLuauFlags(flags: LuauFlagRecord): Promise<void> {
  try {
    const allFlags = await luauFlags.promise;
    const serializedFlags = serializeFlagRecord({ ...allFlags, ...flags });

    await sendAnalysisRequest('setFFlags', { serializedFlags });
    // Also update execution worker if it's running
    if (execution.ready) {
      await sendToWorker(execution, 'setFFlags', { serializedFlags });
    }
  } catch(error) {
    console.error('[Luau] Failed to overload certain flags:', error);
  }
}

// Subscribe to settings changes and sync to WASM
let settingsUnsubscribe: (() => void) | null = null;

export function initSettingsSync(): void {
  if (settingsUnsubscribe) return;

  // Type cast here because all settings will need to update when the callback first runs
  let previousSettings: Readonly<PlaygroundSettings> = {} as PlaygroundSettings;

  settingsUnsubscribe = settings.subscribe(async (newSettings) => {
    if (analysis.ready) {
      if (newSettings.overloadedFlags !== previousSettings.overloadedFlags) await setLuauFlags(newSettings.overloadedFlags);
      if (newSettings.mode !== previousSettings.mode) await setLuauMode(newSettings.mode);
      if (newSettings.solver !== previousSettings.solver) await setLuauSolver(newSettings.solver);
      if (newSettings.lints !== previousSettings.lints) {
        const currentLints = newSettings.lints === 'all' ? (await luauLints.promise).map(v => v.code) : newSettings.lints;
        await setLints(currentLints.join(','));
      }

      previousSettings = newSettings;
    }
  });
}

// Run ID to track and cancel specific runs
let currentRunId = 0;

/**
 * Run the active file and display output.
 */
export async function runCode(): Promise<void> {
  const myRunId = ++currentRunId;
  
  // Set running state before termination to avoid brief isRunning=false gap
  setRunning(true);
  clearOutput();
  setExecutionTime(null);
  
  // Stop any existing execution silently (not user-initiated)
  if (execution.worker) {
    terminateWorker(execution, CANCELLED_ERROR);
  }

  try {
    const code = getActiveFileContent();
    const fileName = get(activeFile);
    
    appendOutput({ type: 'log', text: `Running ${fileName}...` });
    
    // Register all files as modules for require support
    const allFiles = getAllFiles();
    await sendExecutionRequest('registerModules', { modules: allFiles });
    
    if (currentRunId !== myRunId) return;
    
    const { result, elapsed } = await executeCode(code);
    
    if (currentRunId !== myRunId) return;
    
    setExecutionTime(elapsed);
    
    if (result.prints && result.prints.length > 0) {
      result.prints.forEach((values) => {
        appendOutput({ type: 'log', text: '', values });
      });
    } else if (result.output) {
      result.output.split('\n').forEach((line) => {
        appendOutput({ type: 'log', text: line });
      });
    }
    
    if (!result.success && result.error) {
      result.error.split('\n').forEach((line) => {
        appendOutput({ type: 'error', text: line });
      });
    }
  } catch (error) {
    if (currentRunId === myRunId && error instanceof Error && 
        error.message !== STOPPED_ERROR && error.message !== CANCELLED_ERROR) {
      appendOutput({
        type: 'error',
        text: `Error: ${error.message}`,
      });
    }
  } finally {
    if (currentRunId === myRunId) {
      setRunning(false);
      // Terminate execution worker to free memory when not running
      // Worker startup is fast enough (~20-50ms) to recreate on demand
      if (execution.worker) {
        terminateWorker(execution, 'Execution complete');
      }
    }
  }
}

/**
 * Run type checking on the active file and display diagnostics.
 * Uses the analysis worker so it works even during execution.
 */
export async function checkCode(): Promise<void> {
  const myRunId = ++currentRunId;
  
  setRunning(true);
  clearOutput();
  setExecutionTime(null);

  try {
    const code = getActiveFileContent();
    const fileName = get(activeFile);
    
    appendOutput({ type: 'log', text: `Type checking ${fileName}...` });
    
    const { diagnostics, elapsed } = await getDiagnostics(code);
    
    if (currentRunId !== myRunId) return;
    
    setExecutionTime(elapsed);
    
    if (diagnostics.length === 0) {
      appendOutput({ type: 'log', text: '✓ No type errors found' });
    } else {
      const errorCount = diagnostics.filter(d => d.severity === 'error').length;
      const warningCount = diagnostics.filter(d => d.severity === 'warning').length;
      
      const summary = [];
      if (errorCount > 0) summary.push(`${errorCount} error${errorCount !== 1 ? 's' : ''}`);
      if (warningCount > 0) summary.push(`${warningCount} warning${warningCount !== 1 ? 's' : ''}`);
      
      appendOutput({ type: 'log', text: `Found ${summary.join(', ')}:` });
      appendOutput({ type: 'log', text: '' });
      
      for (const diag of diagnostics) {
        const location = `${fileName}(${diag.startLine + 1}, ${diag.startCol + 1})`;
        const type = diag.severity === 'error' ? 'error' : diag.severity === 'warning' ? 'warn' : 'log';
        appendOutput({ type, text: `${location}: ${diag.type}: ${diag.message}` });
      }
    }
  } catch (error) {
    if (currentRunId === myRunId && error instanceof Error && 
        error.message !== STOPPED_ERROR && error.message !== CANCELLED_ERROR) {
      appendOutput({
        type: 'error',
        text: `Error: ${error.message}`,
      });
    }
  } finally {
    if (currentRunId === myRunId) {
      setRunning(false);
    }
  }
}

/**
 * Get bytecode dump for code using the analysis worker.
 */
export async function getBytecode(
  code: string,
  optimizationLevel: number = 2,
  debugLevel: number = 2,
  outputFormat: number = 0,
  showRemarks: boolean = false
): Promise<{ success: boolean; bytecode: string; error?: string }> {
  try {
    const response = await sendAnalysisRequest('getBytecode', { 
      code, 
      optimizationLevel, 
      debugLevel, 
      outputFormat, 
      showRemarks 
    });
    return response.result;
  } catch (error) {
    return {
      success: false,
      bytecode: '',
      error: error instanceof Error ? error.message : String(error),
    };
  }
}

// Export types
export type { LuauDiagnostic, LuauCompletion, ExecuteResult };
