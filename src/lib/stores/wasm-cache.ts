/**
 * Wasm Cache
 * 
 * Used for storing retrieved data from the WASM module.
 */

import { get, writable, type Readable } from 'svelte/store';
import type {
  LuauLint
} from '$lib/luau/types';

// Promise interface that provides it's resolve and reject functions, also contains a 'reset' method for resetting the promise
interface ResolvablePromiseStore<T> extends Readable<Promise<T>> {
  get(): Promise<T>;
  resolve(value: T | PromiseLike<T>): void;
  reject(reason?: unknown): void;
  reset(): void;
}

function resolvablePromiseStore<T>(): ResolvablePromiseStore<T> {
  let resolveCurrentPromise!: (value: T | PromiseLike<T>) => void;
  let rejectCurrentPromise!: (reason?: unknown) => void;

  function freshPromise(): Promise<T> {
    const promise = new Promise<T>((newResolve, newReject) => {
      resolveCurrentPromise = newResolve;
      rejectCurrentPromise = newReject;
    });
    return promise;
  }

  const promiseStore = writable<Promise<T>>(freshPromise());

  return {
    subscribe: promiseStore.subscribe,
    get: () => get(promiseStore),
    resolve: (value) => resolveCurrentPromise(value),
    reject: (reason) => rejectCurrentPromise(reason),
    reset: () => promiseStore.set(freshPromise()),
  };
}

// Store for fetching all Luau lints
export const luauLints = resolvablePromiseStore<LuauLint[]>();
