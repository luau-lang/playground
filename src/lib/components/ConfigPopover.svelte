<script lang="ts">
  import { 
    settings, 
    setMode, 
    setSolver, 
    enableLint,
    disableLint,
    setOptimizationLevel,
    setDebugLevel,
    setCompilerRemarks,
    setOutputFormat,
    setFlagOverloads,
    keybindings,
    setKeybindings,
    type LuauMode, 
    type SolverMode,
    type OptimizationLevel,
    type DebugLevel,
    type OutputFormat,
    type KeybindingMode,
    type LuauFlagRecord
  } from '$lib/stores/settings';
  import { luauFlags, luauLints } from "$lib/luau/shared-data";
  import { luauExperimentalFeatures } from '$lib/constants';
  import Button from '$lib/components/Button.svelte';
  import { Icon } from '$lib/icons';

  const modeOptions: { value: LuauMode; label: string; description: string }[] = [
    { value: 'strict', label: 'Strict', description: 'Full type checking' },
    { value: 'nonstrict', label: 'Nonstrict', description: 'Relaxed type checking' },
    { value: 'nocheck', label: 'No Check', description: 'Disable type checking' },
  ];

  const solverOptions: { value: SolverMode; label: string }[] = [
    { value: 'new', label: 'New' },
    { value: 'old', label: 'Old' },
  ];

  const optimizationOptions: { value: OptimizationLevel; label: string; description: string }[] = [
    { value: 0, label: 'O0', description: 'No optimization' },
    { value: 1, label: 'O1', description: 'Baseline (debuggable)' },
    { value: 2, label: 'O2', description: 'Full (includes inlining)' },
  ];

  const debugOptions: { value: DebugLevel; label: string; description: string }[] = [
    { value: 0, label: 'None', description: 'No debug info' },
    { value: 1, label: 'Lines', description: 'Line info & names' },
    { value: 2, label: 'Full', description: 'Full debug info' },
  ];

  const outputFormat: { value: OutputFormat; label: string; description: string }[] = [
    { value: 0, label: 'VM', description: 'VM bytecode' },
    { value: 1, label: 'IR', description: 'IR bytecode' },
    { value: 2, label: 'x64', description: 'x64 native code' },
    { value: 3, label: 'arm64', description: 'arm64 native code' },
  ];

  const keybindingOptions: { value: KeybindingMode; label: string }[] = [
    { value: 'default', label: 'Default' },
    { value: 'vim', label: 'Vim' },
  ];

  async function getDefaultValuesForFlags(flagNames: string[]): Promise<LuauFlagRecord> {
    const allFlags = await luauFlags.promise;

    const result: LuauFlagRecord = {};
    for (const name of flagNames) {
      if (Object.hasOwn(allFlags, name)) result[name] = allFlags[name];
    }

    return result;
  }

  // Interface Handlers

  async function refreshDiagnostics() {
    const { refreshDiagnostics: _refreshDiagnostics } = await import('$lib/editor/setup');
    setTimeout(() => _refreshDiagnostics(), 50);
  }

  async function handleModeChange(mode: LuauMode) {
    setMode(mode);
    await refreshDiagnostics();
  }

  async function handleSolverChange(solver: SolverMode) {
    setSolver(solver);
    await refreshDiagnostics();
  }

  async function handleSetLintEnabled(lintCode: number | 'all', setEnabled: boolean) {
    if (setEnabled) await enableLint(lintCode);
    else await disableLint(lintCode);

    await refreshDiagnostics();
  }

  async function handleSetFlagOverload(overloads: LuauFlagRecord) {
    await setFlagOverloads(overloads);
    await refreshDiagnostics();
  }

  let popoverEl: HTMLElement;
</script>

<Button 
  size="sm" 
  variant="ghost" 
  class="config-trigger w-8 sm:w-9 px-0" 
  title="Settings"
  popovertarget="config-popover"
>
  <Icon name="gear" size={16} />
</Button>

<div
  bind:this={popoverEl}
  popover="auto"
  id="config-popover"
  class="config-popover m-0 w-80 max-h-[80vh] overflow-y-auto rounded-lg border border-(--border-color) bg-(--bg-secondary) p-4 shadow-xl"
>
  <div class="space-y-4">
    <div>
      <h3 class="text-sm font-semibold text-(--text-primary) mb-1">Settings</h3>
      <p class="text-xs text-(--text-muted)">Configure editor, type checking, lints, and compiler</p>
    </div>

    <!-- Type Checking Section -->
    <div class="space-y-3">
      <span class="text-xs font-semibold text-(--text-secondary) uppercase tracking-wide">Type Checking</span>
      
      <!-- Mode Selection -->
      <div class="space-y-1.5">
        <span class="text-xs text-(--text-muted)">Mode</span>
        <div class="flex gap-1">
          {#each modeOptions as option}
            {@const isSelected = $settings.mode === option.value}
            <button
              type="button"
              class="flex-1 px-2 py-1.5 text-xs rounded-md transition-colors border
                {isSelected 
                  ? 'bg-(--bg-tertiary) border-(--accent) text-(--text-primary)' 
                  : 'hover:bg-(--bg-tertiary) border-transparent text-(--text-secondary)'}"
              title={option.description}
              onclick={() => handleModeChange(option.value)}
            >
              {option.label}
            </button>
          {/each}
        </div>
      </div>

      <!-- Solver Selection -->
      <div class="space-y-1.5">
        <span class="text-xs text-(--text-muted)">Solver</span>
        <div class="flex gap-1">
          {#each solverOptions as option}
            {@const isSelected = $settings.solver === option.value}
            <button
              type="button"
              class="flex-1 px-2 py-1.5 text-xs rounded-md transition-colors border
                {isSelected 
                  ? 'bg-(--bg-tertiary) border-(--accent) text-(--text-primary)' 
                  : 'hover:bg-(--bg-tertiary) border-transparent text-(--text-secondary)'}"
              title="{option.label} type solver"
              onclick={() => handleSolverChange(option.value)}
            >
              {option.label}
            </button>
          {/each}
        </div>
      </div>
    </div>

    <div class="border-t border-(--border-color)"></div>

    <!-- Compiler Section -->
    <div class="space-y-3">
      <span class="text-xs font-semibold text-(--text-secondary) uppercase tracking-wide">Compiler</span>
      
      <!-- Optimization Level -->
      <div class="space-y-1.5">
        <span class="text-xs text-(--text-muted)">Optimization</span>
        <div class="flex gap-1">
          {#each optimizationOptions as option}
            {@const isSelected = $settings.optimizationLevel === option.value}
            <button
              type="button"
              class="flex-1 px-2 py-1.5 text-xs rounded-md transition-colors border
                {isSelected 
                  ? 'bg-(--bg-tertiary) border-(--accent) text-(--text-primary)' 
                  : 'hover:bg-(--bg-tertiary) border-transparent text-(--text-secondary)'}"
              title={option.description}
              onclick={() => setOptimizationLevel(option.value)}
            >
              {option.label}
            </button>
          {/each}
        </div>
      </div>

      <!-- Debug Level -->
      <div class="space-y-1.5">
        <span class="text-xs text-(--text-muted)">Debug Info</span>
        <div class="flex gap-1">
          {#each debugOptions as option}
            {@const isSelected = $settings.debugLevel === option.value}
            <button
              type="button"
              class="flex-1 px-2 py-1.5 text-xs rounded-md transition-colors border
                {isSelected 
                  ? 'bg-(--bg-tertiary) border-(--accent) text-(--text-primary)' 
                  : 'hover:bg-(--bg-tertiary) border-transparent text-(--text-secondary)'}"
              title={option.description}
              onclick={() => setDebugLevel(option.value)}
            >
              {option.label}
            </button>
          {/each}
        </div>
      </div>

      <!-- Output Format -->
      <div class="space-y-1.5">
        <span class="text-xs text-(--text-muted)">Output Format</span>
        <div class="flex gap-1">
          {#each outputFormat as option}
            {@const isSelected = $settings.outputFormat === option.value}
            <button
              type="button"
              class="flex-1 px-2 py-1.5 text-xs rounded-md transition-colors border
                {isSelected 
                  ? 'bg-(--bg-tertiary) border-(--accent) text-(--text-primary)' 
                  : 'hover:bg-(--bg-tertiary) border-transparent text-(--text-secondary)'}"
              title={option.description}
              onclick={() => setOutputFormat(option.value)}
            >
              {option.label}
            </button>
          {/each}
        </div>
      </div>

      <!-- Compiler Remarks -->
      <label class="flex items-center gap-2 cursor-pointer">
        <input
          type="checkbox"
          checked={$settings.compilerRemarks}
          onchange={(e) => setCompilerRemarks(e.currentTarget.checked)}
          class="w-4 h-4 rounded border-(--border-color) bg-(--bg-tertiary) accent-(--accent)"
        />
        <span class="text-xs text-(--text-secondary)">Show compiler remarks</span>
      </label>
    </div>

    <div class="border-t border-(--border-color)"></div>

    <!-- Lints Section -->
    <div class="space-y-3">
      <span class="text-xs font-semibold text-(--text-secondary) uppercase tracking-wide">Lints</span>

      <!-- Enabled Lints -->
      <div class="space-y-1.5">
        <span class="text-xs text-(--text-muted)">Enabled Lints</span>

        <div class="flex flex-col p-2 bg-(--bg-tertiary) max-h-[30vh] border-(--border-color) border rounded-md space-y-1">
          {#await luauLints.promise}
            <p class="text-xs text-(--text-secondary)">Loading lint options...</p>
          {:then allLints} {#if allLints.length > 0}
            {@const currentLints = $settings.lints}

            <label class="flex items-center gap-2 cursor-pointer">
              <input
                type="checkbox"
                checked={currentLints === 'all' || currentLints.length === allLints.length}
                onchange={(e) => handleSetLintEnabled('all', e.currentTarget.checked)}
                class="w-4 h-4 rounded border-(--border-color) bg-(--bg-tertiary) accent-(--accent)"
              />
              <span class="text-xs text-(--text-secondary)">All lints enabled</span>
            </label>

            <div class="border-t border-(--border-color)"></div>

            <div class="overflow-y-auto space-y-1">
              {#each allLints as option (option.code)}
                <label class="flex items-center gap-2 cursor-pointer">
                  <input
                    type="checkbox"
                    checked={currentLints === 'all' || currentLints.includes(option.code)}
                    onchange={(e) => handleSetLintEnabled(option.code, e.currentTarget.checked)}
                    class="w-4 h-4 rounded border-(--border-color) bg-(--bg-tertiary) accent-(--accent)"
                  />
                  <span class="text-xs text-(--text-secondary)">
                    {option.name} (<a class="text-link" target="_blank" rel="noopener noreferrer" href={`https://luau.org/lint/#${option.name.toLowerCase()}-${option.code}`}>{option.code}</a>)
                  </span>
                </label>
              {/each}
            </div>
          {:else}
            <p class="text-xs text-(--text-secondary)">No available lint options were found.</p>
          {/if} {:catch error}
            <p class="text-xs text-error-500">Failed to fetch Luau lint options!</p>
            <p class="text-xs text-(--text-secondary)">{error}</p>
          {/await}
        </div>
      </div>
    </div>

    <div class="border-t border-(--border-color)"></div>

    <!-- Flags & Features Section -->
    <div class="space-y-3">
      <span class="text-xs font-semibold text-(--text-secondary) uppercase tracking-wide">Features</span>

      <p class="text-xs text-(--text-muted)">
        These Luau features are experimental and non-finalized. Things might not always work, use with caution!
      </p>

      <div class="space-y-1.5">
        <span class="text-xs text-(--text-muted)">Features List</span>

        <div class="flex flex-col p-2 bg-(--bg-tertiary) max-h-[30vh] border-(--border-color) border rounded-md space-y-2 overflow-y-auto">
          {#await luauFlags.promise}
            <p class="text-xs text-(--text-secondary)">Loading Luau default flags...</p>
          {:then allFlags}
            {@const overloadedFlags = $settings.overloadedFlags}

            {#each luauExperimentalFeatures as feature (feature.label)}
              {@const isFeatureRolledOut = Object.entries(feature.overloads).every(
                ([k, v]) => (allFlags[k] === v)
              )}

              <!-- We don't need to render the features div if all FValues within default flags are already enabled -->
              {#if !isFeatureRolledOut}
                {@const isChecked = Object.entries(feature.overloads).every(
                  ([k, v]) => (overloadedFlags[k] ?? allFlags[k]) === v
                )}

                <div class="bg-(--bg-secondary) p-2 space-y-1 rounded-md border border-(--border-color)">
                  <label class="flex items-center gap-2 cursor-pointer">
                    <input
                      type="checkbox"
                      checked={isChecked}
                      onchange={async (e) => handleSetFlagOverload(
                        isChecked
                          ? (await getDefaultValuesForFlags(Object.keys(feature.overloads))) // Reset FValues to defaults
                          : feature.overloads
                      )}
                      class="w-4 h-4 min-w-4 rounded border-(--border-color) bg-(--bg-tertiary) accent-(--accent)"
                    />
                    <span class="text-xs text-(--text-secondary) tracking-wide">{feature.label}</span>
                  </label>

                  <div class="border-t border-(--border-color)"></div>

                  <p class="text-xs text-(--text-secondary)">{feature.description}</p>

                  <p class="text-xs text-(--text-secondary) italic">
                    For further information, check out the
                    <a class="text-link" target="_blank" rel="noopener noreferrer" href={feature.referenceURL}>{feature.label} RFC</a>
                  </p>

                  <details class="text-xs text-(--text-muted)">
                    <summary
                      class="hover:bg-(--bg-tertiary) cursor-pointer select-none rounded-md pl-1"
                      title="Show the FFlags that will be modified for this feature"
                    >
                      Show related FFlags
                    </summary>
                    <ul class="space-y-0.5">
                      {#each Object.entries(feature.overloads) as [name, value]}
                        <li>
                          <div class="text-(--text-secondary)">{name}</div>
                          <div class="italic text-(--text-muted)">⤷ {value}</div>
                        </li>
                      {/each}
                    </ul>
                  </details>
                </div>
              {/if}
            {:else}
              <p class="text-xs text-(--text-secondary)">No experimental features are available at this time.</p>
            {/each}
          {:catch error}
            <p class="text-xs text-error-500">Failed to fetch Luau default flags!</p>
            <p class="text-xs text-(--text-secondary)">{error}</p>
          {/await}
        </div>
      </div>
    </div>

    <div class="border-t border-(--border-color)"></div>

    <!-- Editor Section -->
    <div class="space-y-3">
      <span class="text-xs font-semibold text-(--text-secondary) uppercase tracking-wide">Editor</span>

      <!-- Keybindings -->
      <div class="space-y-1.5">
        <label for="keybindings-select" class="text-xs text-(--text-muted)">Keybindings</label>
        <select
          id="keybindings-select"
          value={$keybindings}
          onchange={(e) => setKeybindings(e.currentTarget.value as KeybindingMode)}
          class="w-full px-2 py-1.5 text-xs rounded-md border border-(--border-color) bg-(--bg-tertiary) text-(--text-primary) focus:outline-none focus:border-(--accent) cursor-pointer"
        >
          {#each keybindingOptions as option}
            <option value={option.value}>{option.label}</option>
          {/each}
        </select>
      </div>
    </div>
  </div>
</div>

<style>
  :global(.config-trigger) {
    anchor-name: --config-trigger;
  }

  .config-popover {
    position-anchor: --config-trigger;
    position-area: bottom span-left;
    position-try-fallbacks: flip-block;
    margin-top: 8px;
  }

  .config-popover::backdrop {
    background: transparent;
  }
</style>
