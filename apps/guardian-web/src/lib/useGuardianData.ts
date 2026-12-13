import { useCallback, useEffect, useLayoutEffect, useRef, useState } from "react";

type Loader<T> = (signal: AbortSignal) => Promise<T>;

export function useGuardianData<T>(load: Loader<T> | null, onError?: (error: unknown) => void) {
  const [snapshot, setSnapshot] = useState<{
    load: Loader<T>;
    data: T | null;
    loading: boolean;
  } | null>(null);
  const active = useRef<{ load: Loader<T>; request?: AbortController } | null>(null);

  useLayoutEffect(() => {
    if (!load) return;
    active.current = { load };
    return () => {
      active.current?.request?.abort();
      active.current = null;
    };
  }, [load]);

  const refresh = useCallback(async () => {
    const current = active.current;
    if (!current || current.load !== load) return;
    current.request?.abort();
    const request = new AbortController();
    current.request = request;
    setSnapshot((previous) => ({
      load,
      data: previous?.load === load ? previous.data : null,
      loading: true,
    }));
    try {
      const data = await load(request.signal);
      if (!request.signal.aborted) setSnapshot({ load, data, loading: false });
    } catch (error) {
      if (request.signal.aborted) return;
      setSnapshot({ load, data: null, loading: false });
      onError?.(error);
    }
  }, [load, onError]);

  useEffect(() => {
    void refresh();
  }, [refresh]);

  return {
    data: load && snapshot?.load === load ? snapshot.data : null,
    loading: !!load && (snapshot?.load !== load || snapshot.loading),
    refresh,
  };
}
