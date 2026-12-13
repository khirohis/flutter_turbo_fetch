import Foundation

/// Errors thrown when configuring the Darwin `URLSession` factory.
public enum TurboSessionFactoryError: Error, Equatable, LocalizedError {
  /// Thrown when `FlutterTurboFetchPlugin.setSessionFactory(_:)` is called after
  /// the process-wide `URLSession` has already been initialized.
  case alreadyInitialized

  public var errorDescription: String? {
    switch self {
    case .alreadyInitialized:
      return "URLSession has already been initialized. "
        + "Call FlutterTurboFetchPlugin.setSessionFactory(_:) before the first request."
    }
  }
}

/// Factory protocol for customizing the process-wide `URLSessionConfiguration` and handling
/// authentication challenges used by `flutter_turbo_fetch` on iOS and macOS.
///
/// Register an implementation via `FlutterTurboFetchPlugin.setSessionFactory(_:)` (for example,
/// in `AppDelegate`) before the first HTTP request is issued. The factory is retained for the
/// lifetime of the process and must not hold strong references to UI objects (such as view
/// controllers or windows).
///
/// Both methods provide default implementations via protocol extension, so conforming types only
/// need to implement the customization hooks they require.
public protocol TurboURLSessionFactory {
  /// Customizes the pre-configured default ephemeral `URLSessionConfiguration` in-place before
  /// the shared `URLSession` is created on the first request.
  ///
  /// Throwing an error aborts session creation, leaves the session uninitialized, and reports an
  /// `unknown` error to the triggering request.
  func configure(_ configuration: URLSessionConfiguration) throws

  /// Handles authentication challenges (such as certificate pinning, custom CA roots, or mTLS)
  /// for tasks on the shared `URLSession`.
  ///
  /// - Important: This method may be invoked concurrently on background threads from the
  ///   session's bounded concurrent delegate queue, so implementations must be thread-safe and
  ///   must invoke `completionHandler` exactly once on every code path.
  func handleAuthenticationChallenge(
    _ challenge: URLAuthenticationChallenge,
    for task: URLSessionTask,
    completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
  )
}

public extension TurboURLSessionFactory {
  func configure(_ configuration: URLSessionConfiguration) throws {}

  func handleAuthenticationChallenge(
    _ challenge: URLAuthenticationChallenge,
    for task: URLSessionTask,
    completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
  ) {
    completionHandler(.performDefaultHandling, nil)
  }
}
