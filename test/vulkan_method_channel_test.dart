import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:fvp/src/fvp_method_channel.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();
  const channel = MethodChannel('fvp');

  test('CreateRT forwards the Vulkan option and defaults to false', () async {
    final calls = <MethodCall>[];
    final messenger =
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;
    messenger.setMockMethodCallHandler(channel, (call) async {
      calls.add(call);
      return 42;
    });
    addTearDown(() => messenger.setMockMethodCallHandler(channel, null));
    final platform = MethodChannelFvp();
    expect(
        await platform.createTexture(123, 640, 360, false, vulkan: true), 42);
    expect(await platform.createTexture(123, 640, 360, false), 42);
    expect(calls.map((call) => call.method), ['CreateRT', 'CreateRT']);
    expect(calls[0].arguments, {
      'player': 123,
      'width': 640,
      'height': 360,
      'tunnel': false,
      'vulkan': true,
    });
    expect(calls[1].arguments['vulkan'], false);
  });

  test('SetVulkan forwards player, texture and vulkan flag', () async {
    final calls = <MethodCall>[];
    final messenger =
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;
    messenger.setMockMethodCallHandler(channel, (call) async {
      calls.add(call);
      return null;
    });
    addTearDown(() => messenger.setMockMethodCallHandler(channel, null));
    final platform = MethodChannelFvp();
    await platform.setVulkan(123, 42, true);
    expect(calls.single.method, 'SetVulkan');
    expect(calls.single.arguments, {
      'player': 123,
      'texture': 42,
      'vulkan': true,
    });
  });
}
