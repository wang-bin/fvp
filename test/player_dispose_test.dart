// The native stubs are loaded through the macOS framework paths.
@TestOn('mac-os')
library;

import 'dart:ffi';
import 'dart:io';

import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:fvp/mdk.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  late void Function(bool) allowClose;
  late int Function() closeCalls;

  setUpAll(() async {
    // Libmdk and Libfvp open these relative paths on macOS.
    final packageDir = Directory.current;
    final dir = Directory.systemTemp.createTempSync('fvp-dispose-');
    addTearDown(() {
      Directory.current = packageDir;
      dir.deleteSync(recursive: true);
    });
    for (final name in ['mdk', 'fvp']) {
      Directory('${dir.path}/$name.framework').createSync();
    }
    final mdk = '${dir.path}/mdk.framework/mdk';
    final result = await Process.run('clang', [
      '-dynamiclib',
      '${packageDir.path}/test/native/blocked_player.c',
      '-o',
      mdk,
    ]);
    expect(result.exitCode, 0, reason: '${result.stderr}');
    Link('${dir.path}/fvp.framework/fvp').createSync(mdk);
    Directory.current = dir;

    final lib = DynamicLibrary.open(mdk);
    allowClose = lib.lookupFunction<Void Function(Bool), void Function(bool)>(
        'allowClose');
    closeCalls =
        lib.lookupFunction<Int Function(), int Function()>('closeCalls');
  });

  test('completes when the native player is closed', () async {
    allowClose(false);
    var isDisposed = false;
    final disposal = Player().disposeAsync().then((_) => isDisposed = true);
    await Future<void>.delayed(const Duration(milliseconds: 50));
    expect(isDisposed, isFalse);

    allowClose(true);
    await disposal.timeout(const Duration(seconds: 5));
  });

  test('disposing twice closes the native player once', () async {
    allowClose(true);
    final callsBefore = closeCalls();
    final player = Player();
    player.dispose();
    await player.disposeAsync();
    await player.disposeAsync();
    expect(closeCalls(), callsBefore + 1);
  });

  test('disposal can be retried when the texture is not released', () async {
    allowClose(true);
    final callsBefore = closeCalls();
    var releaseCalls = 0;
    const channel = MethodChannel('fvp');
    final messenger =
        TestDefaultBinaryMessengerBinding.instance.defaultBinaryMessenger;
    messenger.setMockMethodCallHandler(channel, (call) async {
      if (call.method == 'ReleaseRT' && ++releaseCalls == 1) {
        throw PlatformException(code: 'release failed');
      }
      return null;
    });
    addTearDown(() => messenger.setMockMethodCallHandler(channel, null));

    final player = Player();
    player.textureId.value = 1;
    await expectLater(
        player.disposeAsync(), throwsA(isA<PlatformException>()));
    expect(closeCalls(), callsBefore);

    await player.disposeAsync();
    expect(releaseCalls, 2);
    expect(closeCalls(), callsBefore + 1);
  });
}
