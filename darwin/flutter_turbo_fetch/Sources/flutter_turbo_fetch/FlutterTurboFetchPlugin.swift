#if os(iOS)
  import Flutter
#elseif os(macOS)
  import FlutterMacOS
#else
  #error("Unsupported platform.")
#endif
import Foundation

/// Flutter plugin interface layer bridging Pigeon HostApi and main-thread callback dispatch.
public class FlutterTurboFetchPlugin: NSObject, FlutterPlugin, TurboFetchHostApi {
  private let executor: TurboHttpExecutor

  public override convenience init() {
    self.init(executor: TurboHttpExecutor())
  }

  internal init(executor: TurboHttpExecutor) {
    self.executor = executor
    super.init()
  }

  /// Registers (or clears with `nil`) the factory used to customize the process-wide `URLSession`.
  ///
  /// Must be called before the shared `URLSession` is lazily initialized on the first request.
  ///
  /// - Throws: `TurboSessionFactoryError.alreadyInitialized` if the shared `URLSession` has
  ///   already been initialized.
  public static func setSessionFactory(_ factory: TurboURLSessionFactory?) throws {
    try TurboSessionManager.shared.setSessionFactory(factory)
  }

  public static func register(with registrar: FlutterPluginRegistrar) {
    let instance = FlutterTurboFetchPlugin()
    TurboFetchHostApiSetup.setUp(binaryMessenger: messenger(from: registrar), api: instance)
    registrar.publish(instance)
  }

  public func detachFromEngine(for registrar: FlutterPluginRegistrar) {
    detach(binaryMessenger: Self.messenger(from: registrar))
  }

  internal func detach(binaryMessenger: FlutterBinaryMessenger) {
    TurboFetchHostApiSetup.setUp(
      binaryMessenger: binaryMessenger,
      api: nil
    )
    executor.shutdown()
  }

  private static func messenger(from registrar: FlutterPluginRegistrar) -> FlutterBinaryMessenger {
    #if os(iOS)
      return registrar.messenger()
    #elseif os(macOS)
      return registrar.messenger
    #endif
  }

  func executeRequest(
    request: TurboHttpRequest,
    completion: @escaping (Result<TurboHttpResponse, Error>) -> Void
  ) {
    executor.execute(request: request) { response in
      FlutterTurboFetchPlugin.postToMain {
        completion(.success(response))
      }
    }
  }

  func cancelRequest(requestId: String) throws {
    executor.cancel(requestId: requestId)
  }

  internal static func postToMain(_ action: @escaping () -> Void) {
    if Thread.isMainThread {
      action()
    } else {
      DispatchQueue.main.async(execute: action)
    }
  }
}
