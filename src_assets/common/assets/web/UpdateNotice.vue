<script setup lang="ts">
import { onBeforeUnmount, ref, useTemplateRef } from 'vue'
import type { GithubRelease } from './hermes_version'
import { hermesDocs } from './links'
import { updateCommand } from './updateCommand'

const props = defineProps<{ release: GithubRelease; nightly: boolean }>()
const command = updateCommand(props.nightly)
const commandElement = useTemplateRef<HTMLElement>('commandElement')
const copyResult = ref<'copied' | 'selected' | null>(null)
let timer: number | undefined

async function copy() {
  window.clearTimeout(timer)
  try {
    await navigator.clipboard.writeText(command)
    copyResult.value = 'copied'
  } catch {
    // Browsers only offer the clipboard on pages they consider secure, and
    // may refuse it there too. Leave the command selected instead.
    if (commandElement.value) window.getSelection()?.selectAllChildren(commandElement.value)
    copyResult.value = 'selected'
  }
  timer = window.setTimeout(() => { copyResult.value = null }, 4000)
}

onBeforeUnmount(() => window.clearTimeout(timer))
</script>

<template>
  <div class="alert alert-warning">
    <p class="mb-1">{{ $t(nightly ? 'index.new_nightly' : 'index.new_stable') }}</p>
    <strong>{{ release.name }}</strong>
    <p class="mt-3 mb-1">{{ $t('index.update_run') }}</p>
    <div class="update-command">
      <code ref="commandElement">{{ command }}</code>
      <button type="button" class="btn btn-success btn-sm" @click="copy">
        <i class="fa-solid" :class="copyResult === 'copied' ? 'fa-check' : 'fa-copy'" aria-hidden="true"></i>
        {{ $t('index.update_copy') }}
      </button>
    </div>
    <p class="small mb-1" role="status">{{ copyResult ? $t('index.update_' + copyResult) : '' }}</p>
    <p class="small mb-2">{{ $t('index.update_restart') }}</p>
    <div class="d-flex flex-wrap gap-3">
      <a :href="hermesDocs.updating" class="alert-link" target="_blank" rel="noopener noreferrer">{{ $t('index.update_help') }}</a>
      <a v-if="release.html_url" :href="release.html_url" class="alert-link" target="_blank" rel="noopener noreferrer">{{ $t('index.release_page') }}</a>
    </div>
    <pre v-if="release.body" class="text-wrap mt-3 mb-0">{{ release.body }}</pre>
  </div>
</template>

<style scoped>
.update-command {
  display: flex;
  flex-wrap: wrap;
  gap: .6rem;
  align-items: center;
  margin-bottom: .35rem;
}

.update-command code {
  flex: 1 1 14rem;
  min-width: 0;
  padding: .5rem .65rem;
  border: 1px solid var(--hermes-line);
  border-radius: var(--hermes-control-radius);
  background: var(--bs-body-bg);
  color: var(--bs-body-color);
  overflow-wrap: anywhere;
  user-select: all;
}
</style>
