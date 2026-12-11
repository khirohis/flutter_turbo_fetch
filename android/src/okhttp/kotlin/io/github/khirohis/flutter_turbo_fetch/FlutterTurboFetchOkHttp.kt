package io.github.khirohis.flutter_turbo_fetch

import okhttp3.OkHttpClient

/**
 * Factory interface for customizing or supplying the process-wide [OkHttpClient] used by
 * `flutter_turbo_fetch` on Android when built with the default OkHttp3 engine.
 *
 * Implementations may customize [defaultBuilder] (pre-configured with HTTP/2, connection pooling,
 * and dispatcher limits) and return `defaultBuilder.build()`, or return an existing host-managed
 * [OkHttpClient] instance (for example, shared with Retrofit or Coil).
 */
fun interface OkHttpClientFactory {
    fun create(defaultBuilder: OkHttpClient.Builder): OkHttpClient
}

/**
 * Public Android OkHttp3 configuration entry point for `flutter_turbo_fetch`.
 *
 * Register a custom [OkHttpClientFactory] in `Application.onCreate()` before the first HTTP
 * request is issued. The created client is lazily initialized on the first request and retained
 * as a process-lifetime singleton (never shut down by the plugin on Flutter engine detach).
 */
object FlutterTurboFetchOkHttp {
    /**
     * Registers (or clears with `null`) the factory used to create the shared [OkHttpClient].
     *
     * Must be called before the client is lazily initialized on the first request.
     *
     * @throws IllegalStateException if the shared [OkHttpClient] has already been initialized.
     */
    @JvmStatic
    fun setClientFactory(factory: OkHttpClientFactory?) {
        OkHttpClientManager.shared.setClientFactory(factory)
    }
}
