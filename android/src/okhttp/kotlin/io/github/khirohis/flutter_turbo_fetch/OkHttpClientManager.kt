package io.github.khirohis.flutter_turbo_fetch

import okhttp3.Call
import okhttp3.Connection
import okhttp3.ConnectionPool
import okhttp3.Dispatcher
import okhttp3.EventListener
import okhttp3.Handshake
import okhttp3.HttpUrl
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Request
import okhttp3.Response
import java.io.IOException
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.Proxy
import java.security.SecureRandom
import java.security.cert.X509Certificate
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.TimeUnit
import java.util.concurrent.locks.ReentrantLock
import javax.net.ssl.HostnameVerifier
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLSocketFactory
import javax.net.ssl.TrustManager
import javax.net.ssl.X509TrustManager
import kotlin.concurrent.withLock

/**
 * Lazily initialized, process-lifetime OkHttp client manager responsible for maintaining
 * fixed HTTP/2 defaults, optional host-provided client factory customization, and bounded caching
 * of per-request derived clients (timeouts, redirects, and deprecated insecure TLS).
 */
internal class OkHttpClientManager(
    private val defaultFactory: OkHttpClientFactory = defaultClientFactory
) {
    constructor(baseClient: OkHttpClient) : this(OkHttpClientFactory { baseClient })

    private data class DerivedClientKey(
        val connectTimeoutMs: Long?,
        val receiveTimeoutMs: Long?,
        val sendTimeoutMs: Long?,
        val followRedirects: Boolean,
        val allowBadCertificates: Boolean
    )

    private class DerivedClientCache(
        private val maxEntries: Int
    ) {
        private val entries = ConcurrentHashMap<DerivedClientKey, OkHttpClient>()
        private val insertionOrder = ArrayDeque<DerivedClientKey>()

        val size: Int
            get() = entries.size

        inline fun getOrPut(
            key: DerivedClientKey,
            create: () -> OkHttpClient
        ): OkHttpClient {
            entries[key]?.let { return it }
            val created = create()
            synchronized(entries) {
                entries[key]?.let { return it }
                if (entries.size >= maxEntries) {
                    insertionOrder.removeFirstOrNull()?.let { entries.remove(it) }
                }
                entries[key] = created
                insertionOrder.addLast(key)
                return created
            }
        }
    }

    private class ClientState(
        val baseClient: OkHttpClient,
        val derivedClients: DerivedClientCache = DerivedClientCache(MAX_DERIVED_CLIENTS)
    )

    private class InitAttempt(
        val ownerThread: Thread
    ) {
        var result: ClientState? = null
        var error: Throwable? = null
        var finished: Boolean = false
    }

    private val stateLock = ReentrantLock()
    private val initCondition = stateLock.newCondition()

    @Volatile
    private var state: ClientState? = null

    private var currentAttempt: InitAttempt? = null

    private var customFactory: OkHttpClientFactory? = null

    internal val isInitialized: Boolean
        get() = state != null

    internal val derivedClientCacheSize: Int
        get() = state?.derivedClients?.size ?: 0

    fun setClientFactory(factory: OkHttpClientFactory?) {
        stateLock.withLock {
            if (state != null || currentAttempt != null) {
                throw IllegalStateException(
                    "OkHttpClient has already been initialized or is currently initializing. " +
                        "Call FlutterTurboFetchOkHttp.setClientFactory() in Application.onCreate() before the first request."
                )
            }
            customFactory = factory
        }
    }

    private fun ensureState(): ClientState {
        state?.let { return it }

        val myAttempt: InitAttempt
        val isLeader: Boolean
        val activeFactory: OkHttpClientFactory?
        var interrupted = false

        stateLock.withLock {
            state?.let { return it }
            val existing = currentAttempt
            if (existing == null) {
                myAttempt = InitAttempt(Thread.currentThread())
                currentAttempt = myAttempt
                isLeader = true
                activeFactory = customFactory ?: defaultFactory
            } else {
                if (existing.ownerThread === Thread.currentThread()) {
                    throw IllegalStateException(
                        "Reentrant OkHttpClient initialization detected inside OkHttpClientFactory.create()."
                    )
                }
                myAttempt = existing
                isLeader = false
                activeFactory = null
                while (!myAttempt.finished) {
                    try {
                        initCondition.await()
                    } catch (_: InterruptedException) {
                        interrupted = true
                    }
                }
            }
        }
        if (interrupted) {
            Thread.currentThread().interrupt()
        }

        if (!isLeader) {
            myAttempt.result?.let { return it }
            throw myAttempt.error ?: IllegalStateException("OkHttpClient initialization failed.")
        }

        // Run host factory outside stateLock so concurrent/reentrant setClientFactory never deadlocks.
        val createdState = try {
            val createdClient = activeFactory!!.create(createDefaultBaseClientBuilder())
            ClientState(baseClient = createdClient)
        } catch (t: Throwable) {
            stateLock.withLock {
                myAttempt.error = t
                myAttempt.finished = true
                if (currentAttempt === myAttempt) {
                    currentAttempt = null
                }
                initCondition.signalAll()
            }
            throw t
        }

        stateLock.withLock {
            state = createdState
            myAttempt.result = createdState
            myAttempt.finished = true
            if (currentAttempt === myAttempt) {
                currentAttempt = null
            }
            initCondition.signalAll()
        }
        return createdState
    }

    fun ensureReady() {
        // Intentionally no-op: client creation is deferred until the first request.
    }

    internal fun ensureClient(): OkHttpClient = ensureState().baseClient

    fun acquireClient(request: TurboHttpRequest): OkHttpClient {
        val currentState = ensureState()
        val connectTimeoutMs = normalizeTimeoutMs(request.connectTimeoutMs)
        val receiveTimeoutMs = normalizeTimeoutMs(request.receiveTimeoutMs)
        val sendTimeoutMs = normalizeTimeoutMs(request.sendTimeoutMs)
        val key = DerivedClientKey(
            connectTimeoutMs = connectTimeoutMs,
            receiveTimeoutMs = receiveTimeoutMs,
            sendTimeoutMs = sendTimeoutMs,
            followRedirects = request.followRedirects,
            allowBadCertificates = request.allowBadCertificates
        )
        return currentState.derivedClients.getOrPut(key) {
            buildDerivedClient(
                sharedClient = currentState.baseClient,
                connectTimeoutMs = connectTimeoutMs,
                receiveTimeoutMs = receiveTimeoutMs,
                sendTimeoutMs = sendTimeoutMs,
                followRedirects = request.followRedirects,
                allowBadCertificates = request.allowBadCertificates
            )
        }
    }

    internal fun resetForTesting() {
        stateLock.withLock {
            state = null
            currentAttempt?.let {
                it.error = IllegalStateException("OkHttpClientManager reset for testing.")
                it.finished = true
            }
            currentAttempt = null
            customFactory = null
            initCondition.signalAll()
        }
    }

    private fun buildDerivedClient(
        sharedClient: OkHttpClient,
        connectTimeoutMs: Long?,
        receiveTimeoutMs: Long?,
        sendTimeoutMs: Long?,
        followRedirects: Boolean,
        allowBadCertificates: Boolean
    ): OkHttpClient {
        val delegateEventListenerFactory = sharedClient.eventListenerFactory
        val clientBuilder = sharedClient.newBuilder()
            .followRedirects(followRedirects)
            .followSslRedirects(followRedirects)
            .eventListenerFactory { call ->
                PhaseTrackingEventListener(delegateEventListenerFactory.create(call))
            }

        connectTimeoutMs?.let {
            clientBuilder.connectTimeout(it, TimeUnit.MILLISECONDS)
        }
        receiveTimeoutMs?.let {
            clientBuilder.readTimeout(it, TimeUnit.MILLISECONDS)
        }
        sendTimeoutMs?.let {
            clientBuilder.writeTimeout(it, TimeUnit.MILLISECONDS)
        }

        if (allowBadCertificates) {
            configureInsecureTls(clientBuilder)
        }

        return clientBuilder.build()
    }

    private fun configureInsecureTls(builder: OkHttpClient.Builder) {
        builder.sslSocketFactory(insecureSslSocketFactory, insecureTrustManager)
        builder.hostnameVerifier(insecureHostnameVerifier)
    }

    /**
     * Transparently wraps the host client's [EventListener] to track connect / TLS handshake
     * phase boundaries via [OkHttpCallPhaseTracker] attached to [Request.tag], without altering
     * or suppressing any host listener callbacks.
     */
    private class PhaseTrackingEventListener(
        private val delegate: EventListener
    ) : EventListener() {
        private fun tracker(call: Call): OkHttpCallPhaseTracker? =
            call.request().tag(OkHttpCallPhaseTracker::class.java)

        override fun callStart(call: Call) = delegate.callStart(call)

        override fun proxySelectStart(call: Call, url: HttpUrl) = delegate.proxySelectStart(call, url)

        override fun proxySelectEnd(call: Call, url: HttpUrl, proxies: List<Proxy>) =
            delegate.proxySelectEnd(call, url, proxies)

        override fun dnsStart(call: Call, domainName: String) {
            tracker(call)?.inConnectPhase = true
            delegate.dnsStart(call, domainName)
        }

        override fun dnsEnd(call: Call, domainName: String, inetAddressList: List<InetAddress>) =
            delegate.dnsEnd(call, domainName, inetAddressList)

        override fun connectStart(call: Call, inetSocketAddress: InetSocketAddress, proxy: Proxy) {
            tracker(call)?.inConnectPhase = true
            delegate.connectStart(call, inetSocketAddress, proxy)
        }

        override fun secureConnectStart(call: Call) {
            tracker(call)?.inConnectPhase = true
            delegate.secureConnectStart(call)
        }

        override fun secureConnectEnd(call: Call, handshake: Handshake?) =
            delegate.secureConnectEnd(call, handshake)

        override fun connectEnd(
            call: Call,
            inetSocketAddress: InetSocketAddress,
            proxy: Proxy,
            protocol: Protocol?
        ) {
            tracker(call)?.inConnectPhase = false
            delegate.connectEnd(call, inetSocketAddress, proxy, protocol)
        }

        override fun connectFailed(
            call: Call,
            inetSocketAddress: InetSocketAddress,
            proxy: Proxy,
            protocol: Protocol?,
            ioe: IOException
        ) = delegate.connectFailed(call, inetSocketAddress, proxy, protocol, ioe)

        override fun connectionAcquired(call: Call, connection: Connection) {
            tracker(call)?.inConnectPhase = false
            delegate.connectionAcquired(call, connection)
        }

        override fun connectionReleased(call: Call, connection: Connection) =
            delegate.connectionReleased(call, connection)

        override fun requestHeadersStart(call: Call) {
            tracker(call)?.inConnectPhase = false
            delegate.requestHeadersStart(call)
        }

        override fun requestHeadersEnd(call: Call, request: Request) =
            delegate.requestHeadersEnd(call, request)

        override fun requestBodyStart(call: Call) {
            tracker(call)?.inConnectPhase = false
            delegate.requestBodyStart(call)
        }

        override fun requestBodyEnd(call: Call, byteCount: Long) =
            delegate.requestBodyEnd(call, byteCount)

        override fun requestFailed(call: Call, ioe: IOException) =
            delegate.requestFailed(call, ioe)

        override fun responseHeadersStart(call: Call) {
            tracker(call)?.inConnectPhase = false
            delegate.responseHeadersStart(call)
        }

        override fun responseHeadersEnd(call: Call, response: Response) =
            delegate.responseHeadersEnd(call, response)

        override fun responseBodyStart(call: Call) = delegate.responseBodyStart(call)

        override fun responseBodyEnd(call: Call, byteCount: Long) =
            delegate.responseBodyEnd(call, byteCount)

        override fun responseFailed(call: Call, ioe: IOException) =
            delegate.responseFailed(call, ioe)

        override fun callEnd(call: Call) = delegate.callEnd(call)

        override fun callFailed(call: Call, ioe: IOException) = delegate.callFailed(call, ioe)

        override fun canceled(call: Call) = delegate.canceled(call)

        override fun satisfactionFailure(call: Call, response: Response) =
            delegate.satisfactionFailure(call, response)

        override fun cacheHit(call: Call, response: Response) = delegate.cacheHit(call, response)

        override fun cacheMiss(call: Call) = delegate.cacheMiss(call)

        override fun cacheConditionalHit(call: Call, cachedResponse: Response) =
            delegate.cacheConditionalHit(call, cachedResponse)
    }

    companion object {
        private const val DEFAULT_MAX_REQUESTS = 64
        private const val DEFAULT_MAX_REQUESTS_PER_HOST = 32
        private const val DEFAULT_MAX_IDLE_CONNECTIONS = 16
        private const val MAX_DERIVED_CLIENTS = 16

        private val defaultClientFactory = OkHttpClientFactory { defaultBuilder ->
            defaultBuilder.build()
        }

        internal val shared: OkHttpClientManager = OkHttpClientManager()

        internal fun resetSharedForTesting() {
            shared.resetForTesting()
        }

        private val insecureTrustManager: X509TrustManager by lazy {
            object : X509TrustManager {
                override fun checkClientTrusted(chain: Array<X509Certificate>, authType: String) {}
                override fun checkServerTrusted(chain: Array<X509Certificate>, authType: String) {}
                override fun getAcceptedIssuers(): Array<X509Certificate> = arrayOf()
            }
        }

        private val insecureSslSocketFactory: SSLSocketFactory by lazy {
            val sslContext = SSLContext.getInstance("TLS")
            sslContext.init(null, arrayOf<TrustManager>(insecureTrustManager), SecureRandom())
            sslContext.socketFactory
        }

        private val insecureHostnameVerifier: HostnameVerifier by lazy {
            HostnameVerifier { _, _ -> true }
        }

        private fun normalizeTimeoutMs(timeoutMs: Long?): Long? =
            timeoutMs?.coerceIn(0L, Int.MAX_VALUE.toLong())

        private fun createDispatcher(): Dispatcher = Dispatcher().apply {
            maxRequests = DEFAULT_MAX_REQUESTS
            maxRequestsPerHost = DEFAULT_MAX_REQUESTS_PER_HOST
        }

        private fun createDefaultBaseClientBuilder(): OkHttpClient.Builder =
            OkHttpClient.Builder()
                .dispatcher(createDispatcher())
                .connectionPool(ConnectionPool(DEFAULT_MAX_IDLE_CONNECTIONS, 5, TimeUnit.MINUTES))
                .protocols(listOf(Protocol.HTTP_2, Protocol.HTTP_1_1))
    }
}
