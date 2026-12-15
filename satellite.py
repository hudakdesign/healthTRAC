# Imports
import json
import queue
import subprocess
import sys
import threading
import time

import numpy
import requests
import sounddevice as sd
import soundfile as sf
from flask import Flask

assert numpy


# Constants
DEVICE_ID = 0
NUM_CHANNELS = sd.query_devices(DEVICE_ID)["max_input_channels"]
MICROPHONE_FREQUENCY = sd.query_devices(DEVICE_ID)["default_samplerate"]

FILE_EXTENSION = "flac"
HUB_API_URL = "http://10.42.0.1:8080/recording"
DIAGNOSTIC_API_PORT = 8080
SLEEP_TIME = 1
TIMEOUT_TIME_SECONDS = (
    4  # including sleep time, this means theres at most a 5 second delay before pausing
)
RECORDING_DIRECTORY = "recordings/"
CHUNK_TIME_MINUTES = 1
CHUNK_TIME_NS = (
    CHUNK_TIME_MINUTES * 60 * 1e9
)  # minutes * 60 (sec in minute) * 1e9 (ns in sec)
# frequency is 16000hz, 1500 frames per chunk. taking a sample every 250 frames will yield a 64hz polling rate
DIAGNOSTIC_SAMPLE_RATE = 250  # takes a sample every 250 frames
FRAME_TIME_NS = int((1.0 / MICROPHONE_FREQUENCY) * 1e9)
AUDIO_BLOCK_QUEUE_LENGTH = 10
DIAGNOSTIC_QUEUE_LENGTH = 2000


# Globals
app = Flask(__name__)

audio_block_queue = queue.Queue(
    maxsize=AUDIO_BLOCK_QUEUE_LENGTH
)  # used to queue up audio chunks from callback for writing
diagnostic_frame_queue = queue.Queue(
    maxsize=DIAGNOSTIC_QUEUE_LENGTH
)  # used to queue up audio diagnostics data to share with the hub

last_poll_time = 0  # used for poll timing
last_poll_time_lock = threading.Lock()
running = True  # controls if the whole system is running
running_lock = threading.Lock()
recording = True  # controls if the data recorder is recording
recording_lock = threading.Lock()


# Tasks:
# record audio data
def audio_data_recorder() -> None:
    # callback function used to process every block of audio data
    # this is from a separate thread
    # queue heavily downsampled data from each block
    def callback(indata, frames, t_, status) -> None:
        if status:
            print(status, file=sys.stderr)
        audio_block_queue.put(indata.copy())

        # if a block is 1500 frames, and the sample rate is 16000hz,
        # then when we get a block the start time is roughly (1500 / 16000) seconds before the current time
        # this isnt perfectly accurate, but it should be good enough for diagnostics
        # a frame represents audio from ((1 / MICROPHONE_FREQUENCY) * 1e9) nanoseconds
        # the block should start at curr_time - frame_time_ns * frames (the number of frames)

        block_start_time = time.time_ns() - FRAME_TIME_NS * frames
        # print("-" * 80)
        # print(f"Callback called again after {(curr_time - get_last_poll_time()) / 1e6} milliseconds")
        # print(f"Number of frames {frames}")

        # collect diagnostic data at 64hz
        # loop through indata with a step of `DIAGNOSTIC_SAMPLE_RATE`
        # print("Frames in block")
        for i in range(0, len(indata), DIAGNOSTIC_SAMPLE_RATE):
            new_diagnostic_frame = {}
            new_diagnostic_frame["timestamp"] = block_start_time + (
                i * FRAME_TIME_NS
            )  # calculates time at frame recording
            new_diagnostic_frame["sensors"] = indata[i].copy()
            diagnostic_frame_queue.put(new_diagnostic_frame)  # queue up the frame

        #     print(f"Index {i}: {new_diagnostic_frame}")
        # print("-" * 80)
        print(f"audio_block_queue length: {audio_block_queue.qsize()}")
        print(f"diagnostic_frame_queue length: {diagnostic_frame_queue.qsize()}")

    # query device for sample rate and channel count
    device_info = sd.query_devices(DEVICE_ID)
    sample_rate = int(device_info["default_samplerate"])
    channels = device_info["max_input_channels"]

    # record data to file
    # update to change filename for each chunk
    while get_running_state():
        if get_recording_state():
            # each time recording is restarted update the filename
            file_path = (
                f"{RECORDING_DIRECTORY}recording_{time.time_ns()}.{FILE_EXTENSION}"
            )
            next_chunk_time = time.time_ns() + CHUNK_TIME_NS

            # Look into modifying logic to avoid reopening the input stream / minimize data loss
            with (
                sf.SoundFile(
                    file_path, mode="x", samplerate=sample_rate, channels=channels
                ) as file,
                sd.InputStream(
                    samplerate=sample_rate,
                    device=DEVICE_ID,
                    channels=channels,
                    callback=callback,
                ),
            ):
                print("New recording started")

                while (
                    get_recording_state()
                    and get_running_state()
                    and (time.time_ns() < next_chunk_time)
                ):
                    # restart the recording after a set amount of time passes to help avoid corruption
                    file.write(audio_block_queue.get())
        else:
            time.sleep(SLEEP_TIME)

    # stop and resume recording based on global recording flag
    print("audio_data_recorder(): Shutting down")


# check recording flag
def recording_flag_checker() -> None:
    # poll hub to check if recording should be happening
    # use a request timeout to pause recording if hub is down
    # (implemented mutex to be safe): determine if lock is necessary for running and recording
    while get_running_state():
        try:  # try to request the hub api
            response = requests.get(HUB_API_URL, timeout=TIMEOUT_TIME_SECONDS)

            if response.text == "True":
                set_recording_state(True)
            else:
                set_recording_state(False)
        except Exception as inst:
            set_recording_state(False)
            print(f"recording_flag_checker(): {inst}")

        time.sleep(SLEEP_TIME)
    print("recording_flag_checker(): Shutting down")


# diagnostics api (main)
def diagnostics_api_server() -> None:
    # host flask app making diagnostics data accessible at route
    # consume items from the queue
    @app.route("/")
    def diagnostics_api() -> str:
        # fill dictionary with diagnostics data from queue until queue is empty
        # once the dictionary is ready, call json.dumps() and return it

        # new response format
        response_dict = {
            "subsystemType": "MIC",
            "dataPolls": {
                "timestamps": [],
            },
            "timeSent": 0,
            "isRecording": False
        }

        # add an array for each channel
        for channel_index in range(NUM_CHANNELS):
            response_dict["dataPolls"][f"channel{channel_index}"] = []

        # while the queue isnt empty,
        # get frames from it and add them to the response json
        while not diagnostic_frame_queue.empty():
            diagnostic_frame = diagnostic_frame_queue.get()
            response_dict["dataPolls"]["timestamps"].append(
                diagnostic_frame["timestamp"]
            )

            # populate the sensors part of things
            for channel_index in range(NUM_CHANNELS):
                response_dict["dataPolls"][f"channel{channel_index}"].append(
                    float(diagnostic_frame["sensors"][channel_index])
                )

        # once the queue is emptied,
        # add if the subsystem is recording or not
        with recording_lock:
            response_dict["isRecording"] = recording

        # add the time that it is getting sent,
        response_dict["timeSent"] = int(time.time_ns() // 1e6)
        # turn it into json string and send it off
        return json.dumps(response_dict)

    app.run(host="0.0.0.0", port=DIAGNOSTIC_API_PORT, debug=False)

    print("diagnostics_api_server(): Shutting down")


def queue_tester() -> None:
    while running:
        diagnostic_frame = diagnostic_frame_queue.get(timeout=1)
        print(f"queue_tester(): {diagnostic_frame}")

    print("queue_tester(): Shutting down")


# Utility functions:
# gets recording in a thread-safe manner
def get_recording_state() -> bool:
    with recording_lock:
        return recording


# sets recording in a thread-safe manner
def set_recording_state(recording_state: bool) -> None:
    global recording

    with recording_lock:
        recording = recording_state


# gets running in a thread-safe manner
def get_running_state() -> bool:
    with running_lock:
        return running


# sets running in a thread-safe manner
def set_running_state(running_state: bool) -> None:
    global running

    with running_lock:
        running = running_state


if __name__ == "__main__":
    # make sure that the recording directory is set up
    subprocess.call(["mkdir", "-p", RECORDING_DIRECTORY])

    recording_flag_checker_thread = threading.Thread(target=recording_flag_checker)
    audio_data_recorder_thread = threading.Thread(target=audio_data_recorder)
    # queue_tester_thread = threading.Thread(target=queue_tester)

    recording_flag_checker_thread.start()
    time.sleep(1)
    audio_data_recorder_thread.start()
    # queue_tester_thread.start()

    diagnostics_api_server()

    # when the api server is closed
    # shut down all the threads
    print("main(): Shutting everything down")
    set_running_state(False)
