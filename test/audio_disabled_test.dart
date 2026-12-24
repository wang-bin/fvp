// The native stubs are loaded through the macOS framework paths.
@TestOn('mac-os')
library;

import 'dart:ffi';
import 'dart:io';

import 'package:ffi/ffi.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:fvp/fvp.dart' as fvp;
import 'package:fvp/mdk.dart' show MediaType;
import 'package:fvp/src/generated_bindings.dart';
import 'package:video_player_platform_interface/video_player_platform_interface.dart';

void main() {
  TestWidgetsFlutterBinding.ensureInitialized();

  late void Function() clearCalls;
  late Pointer<Utf8> Function() recordedCalls;

  setUpAll(() async {
    // Libmdk and Libfvp open these relative paths on macOS.
    final packageDir = Directory.current;
    final dir = Directory.systemTemp.createTempSync('fvp-audio-');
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
      '${packageDir.path}/test/native/recording_player.c',
      '-o',
      mdk,
    ]);
    expect(result.exitCode, 0, reason: '${result.stderr}');
    Link('${dir.path}/fvp.framework/fvp').createSync(mdk);
    Directory.current = dir;

    final lib = DynamicLibrary.open(mdk);
    clearCalls =
        lib.lookupFunction<Void Function(), void Function()>('clearCalls');
    recordedCalls = lib.lookupFunction<Pointer<Utf8> Function(),
        Pointer<Utf8> Function()>('recordedCalls');

    final api = calloc<mdkPlayerAPI>();
    addTearDown(() => calloc.free(api));
    final slots = api.cast<Pointer<Void>>();
    for (var i = 0; i < sizeOf<mdkPlayerAPI>() ~/ sizeOf<IntPtr>(); ++i) {
      slots[i] = lib.lookup('ignoreCall');
    }
    api.ref.setMedia = lib.lookup('recordSetMedia');
    api.ref.setActiveTracks = lib.lookup('recordSetActiveTracks');
    lib.lookupFunction<Void Function(Pointer<mdkPlayerAPI>),
        void Function(Pointer<mdkPlayerAPI>)>('setPlayerApi')(api);
  });

  Future<String> callsOfCreate(Map<String, Object> options) async {
    fvp.registerWith(options: options);
    clearCalls();
    await VideoPlayerPlatform.instance.createWithOptions(
      VideoCreationOptions(
        dataSource:
            DataSource(sourceType: DataSourceType.file, uri: 'file:///a.mp4'),
        viewType: VideoViewType.textureView,
      ),
    );
    return recordedCalls().toDartString().trim();
  }

  test('audio.disabled turns the audio off between setMedia and prepare',
      () async {
    final audio = MediaType.audio.rawValue;
    expect(await callsOfCreate({'audio.disabled': true}),
        'setMedia setActiveTracks($audio,0) prepare');
  });

  test('the default tracks are kept without the option', () async {
    await callsOfCreate({'audio.disabled': true});
    expect(await callsOfCreate({}), 'setMedia prepare');
  });
}
