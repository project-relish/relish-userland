/*
 * rectest: records the microphone the way an app does (AVAudioSession + AVAudioRecorder, through audiomxd and the virtual audio
 * device), so that the path of Voice Memos and the camera can be tested without the UI.
 *   rectest OUT.wav [SECONDS] [default|measurement|voicechat|video]
 * Prints one line: how much came and how loud it is. Signed with rectest-ents.plist. MIT, as userland/.
 */
#import <AVFoundation/AVFoundation.h>
#include <math.h>

int
main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc < 2) {
			fprintf(stderr, "usage: rectest OUT.wav [SECONDS] [default|measurement|voicechat|video]\n");
			return 2;
		}
		NSURL *url = [NSURL fileURLWithPath:@(argv[1])];
		double seconds = argc > 2 ? atof(argv[2]) : 3;
		const char *name = argc > 3 ? argv[3] : "default";
		BOOL chat = !strcmp(name, "voicechat");
		AVAudioSessionMode mode = chat ? AVAudioSessionModeVoiceChat : !strcmp(name, "measurement") ? AVAudioSessionModeMeasurement :
		    !strcmp(name, "video") ? AVAudioSessionModeVideoRecording : AVAudioSessionModeDefault;
		AVAudioSession *session = AVAudioSession.sharedInstance;
		NSError *error = nil;

		if (![session setCategory:chat ? AVAudioSessionCategoryPlayAndRecord : AVAudioSessionCategoryRecord mode:mode options:0 error:&error]) {
			printf("%-12s category refused: %s\n", name, error.description.UTF8String);
		}
		error = nil;
		if (![session setActive:YES error:&error]) {
			printf("%-12s session refused: %s\n", name, error.description.UTF8String);
		}
		[NSFileManager.defaultManager removeItemAtURL:url error:nil];
		error = nil;
		AVAudioRecorder *recorder = [[AVAudioRecorder alloc] initWithURL:url settings:@{ AVFormatIDKey: @(kAudioFormatLinearPCM),
			AVSampleRateKey: @48000, AVNumberOfChannelsKey: @1, AVLinearPCMBitDepthKey: @16, AVLinearPCMIsFloatKey: @NO,
			AVLinearPCMIsBigEndianKey: @NO } error:&error];
		BOOL started = recorder != nil && [recorder record];

		if (!started) {
			printf("%-12s DOES NOT START%s%s\n", name, error ? ": " : "", error ? error.description.UTF8String : "");
		}
		if (started) {
			[NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]];
			[recorder stop];
			error = nil;
			AVAudioFile *file = [[AVAudioFile alloc] initForReading:url commonFormat:AVAudioPCMFormatInt16 interleaved:YES error:&error];
			AVAudioPCMBuffer *buffer = file.length > 0 ?
			    [[AVAudioPCMBuffer alloc] initWithPCMFormat:file.processingFormat frameCapacity:(AVAudioFrameCount)file.length] : nil;
			double sum = 0;
			int peak = 0;

			if (buffer != nil && [file readIntoBuffer:buffer error:&error]) {
				const int16_t *s = buffer.int16ChannelData[0];

				for (AVAudioFrameCount i = 0; i < buffer.frameLength; i++) {
					peak = MAX(peak, abs(s[i]));
					sum += (double)s[i] * s[i];
				}
			}
			unsigned n = buffer.frameLength;
			AVAudioSessionPortDescription *in = session.currentRoute.inputs.firstObject;

			printf("%-12s %.2f s, %s%.1f dB, peak %d, from %s, %ld in\n", name, n / 48000.0, peak ? "SOUND " : "SILENCE ",
			    sum > 0 ? 10 * log10(sum / n / 32768.0 / 32768.0) : -120.0, peak, in ? in.portName.UTF8String : "no input",
			    (long)session.inputNumberOfChannels);
		}
		[session setActive:NO error:nil];
		return started ? 0 : 1;
	}
}
