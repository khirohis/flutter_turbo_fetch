#
# To learn more about a Podspec see http://guides.cocoapods.org/syntax/podspec.html.
# Run `pod lib lint flutter_turbo_fetch.podspec` to validate before publishing.
#
Pod::Spec.new do |s|
  s.name             = 'flutter_turbo_fetch'
  s.version          = '0.0.1'
  s.summary          = 'High-performance HTTP/2 batch fetch and zero-copy transform plugin for Dio.'
  s.description      = <<-DESC
High-performance HTTP/2 batch fetch and zero-copy transform plugin for Dio.
                       DESC
  s.homepage         = 'https://github.com/khirohis/flutter_turbo_fetch'
  s.license          = { :file => '../LICENSE' }
  s.author           = { 'khirohis' => 'khirohis@users.noreply.github.com' }
  s.source           = { :path => '.' }
  s.source_files = 'flutter_turbo_fetch/Sources/flutter_turbo_fetch/**/*.swift'
  s.resource_bundles = {'flutter_turbo_fetch_privacy' => ['flutter_turbo_fetch/Sources/flutter_turbo_fetch/PrivacyInfo.xcprivacy']}
  s.ios.dependency 'Flutter'
  s.osx.dependency 'FlutterMacOS'
  s.ios.deployment_target = '13.0'
  s.osx.deployment_target = '10.15'

  # Flutter.framework does not contain a i386 slice.
  s.pod_target_xcconfig = { 'DEFINES_MODULE' => 'YES', 'EXCLUDED_ARCHS[sdk=iphonesimulator*]' => 'i386' }
  s.swift_version = '5.0'
end
