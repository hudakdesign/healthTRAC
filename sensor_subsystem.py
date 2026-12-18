"""Module containing classes for interfacing with all sensor subsystems in healthTRAC"""

# Imports:
import json
import sqlite3
import subprocess
import threading
import time

import jsonschema
import pandas as pd
import requests

# Constants:
REQUEST_TIMEOUT_SECONDS = 1
SUBSYSTEM_POLL_FREQUENCY_SECONDS = 1
AGGREGATE_SHORT_LENGTH = 120
AGGREGATE_SHORT_FREQUENCY_INDICES = 25  # every n indices
ONLINE_THRESHOLD_MS = 2000  # num of ms until a subsystem is considered offline


# Classes:
class SensorSubsystem:
    """Generic parent class for retrieving data from sensor subsystems

    Attributes:
        database_name: The filename for the database.
        con: The database connection object.
        subsystem_url: The URL for accessing the microphone array.
        raw_data_polls: A dataframe for containing received raw data polls.
        raw_data_polls_lock: A lock for protecting raw_data_polls.
        aggregate_data_polls_short: A short term dataframe of aggregate data
            polls.
        aggregate_data_polls_short_lock: A lock for protecting the short term
            dataframe.
        aggregate_data_polls_long: A long term dataframe of aggregate data
            polls.
        updater_thread: A thread which is used for continuously updating the
            data at a given frequency.
        is_updating: A boolean value for if the subsystem is currently updating
            values.
        is_connected: A boolean value for if the subsystem is connected.
            this is set if the request succeeds or not.
        last_receive_time: The last time in ms that a response was received
            from the subsystem.
        notes: Anything notable about the subsystem e.g. abnormal placement.
    """

    def __init__(self, database_name, subsystem_url, notes) -> None:
        # Check that the data directory exists
        subprocess.run(["mkdir", "-p", "data"], check=False)

        self.database_name = database_name
        self.con = None  # this should get set on first save to db
        self.subsystem_url = subsystem_url
        self.raw_data_polls = None
        self.raw_data_polls_lock = threading.Lock()
        self.aggregate_data_polls_short = None
        self.aggregate_data_polls_short_lock = threading.Lock()
        self.aggregate_data_polls_long = None
        self.updater_thread = None
        self.is_updating = False
        self.is_connected = False
        self.last_receive_time = 0
        self.notes = notes
        self.schema = None

    def _poll_subsystem(self, port=80) -> dict | None:
        """Request data from `subsystem_url` and return it as a dict

        Attempts to request data from `subsystem_url` and parses the json into
        a dict before returning it. If the request times out then
        `is_connected` is set to `False` and returns `False`; otherwise, it is
        set to `True`.
        """

        try:
            # tries to get the data from the `subsystem_url`
            response = requests.get(
                f"http://{self.subsystem_url}:{port}/", timeout=REQUEST_TIMEOUT_SECONDS
            )
            self.last_receive_time = time.time_ns()
        except requests.exceptions.ConnectTimeout:
            print(f"Request to {self.subsystem_url} timed out")

            # if something goes wrong, then `is_connected` should be `False`
            self.is_connected = False
            # and return early
            return None

        except requests.exceptions.RequestException as inst:
            print(inst)
            return None

        # if the response came though then
        self.is_connected = True
        return response.json()

    # def _load_schema(schema_path) -> dict:
    #     """Loads json schema from json file at specified file path"""
    #     with open(schema_path, "r") as f:
    #         schema = json.load(f)

    def _validate_response(self, response) -> bool:
        """Validates subsystem response against corresponding json schema"""

        try:
            jsonschema.validate(instance=response, schema=self.schema)
            return True
        except jsonschema.ValidationError:
            return False

    def _process_response(self, response) -> pd.DataFrame:
        """Loads response into a dataframe and returns it"""

        poll_df = pd.DataFrame(response["dataPolls"])
        return poll_df

    def _save_data_to_database(self, poll_df) -> None:
        """Inserts the incoming poll dataframe into the database"""

        if self.con is None:
            self.con = sqlite3.connect(f"data/{self.database_name}.db")

        df_to_save = poll_df.copy()
        df_to_save.insert(0, "receiveTime", int(self.last_receive_time // 1e6))  # rx time ms
        df_to_save.to_sql(name="data_polls", con=self.con, if_exists="append")

    def _update_aggregate_data(self) -> None:
        """Updates aggregate data buffers using data from `raw_data_polls`

        Takes every set number of data polls and puts them into
        `raw_data_polls`. Drops oldest rows that are outside of the allowed
        length. Also consume / remove the rows of `raw_data_polls` that have
        been aggregated.
        """

        # takes out the data to be aggregated from raw_data_polls
        with self.raw_data_polls_lock:
            # number of polls that cant yet be aggregated
            num_polls_outside_bin = (
                len(self.raw_data_polls) % AGGREGATE_SHORT_FREQUENCY_INDICES
            )
            # the length of the data that will be aggregated
            data_to_aggregate_len = len(self.raw_data_polls) - num_polls_outside_bin

            # make sure all of the polls fit into the bin
            data_to_aggregate = self.raw_data_polls.iloc[:data_to_aggregate_len]

            # remove the polls that have been taken out to aggregate
            self.raw_data_polls = self.raw_data_polls.iloc[len(data_to_aggregate) :]

            # reset the index and get rid of the old one
            self.raw_data_polls = self.raw_data_polls.reset_index()
            self.raw_data_polls = self.raw_data_polls.drop(columns=["index"])

        # take out every n polls to use as aggregate values
        new_aggregate_data = data_to_aggregate.iloc[::AGGREGATE_SHORT_FREQUENCY_INDICES]

        # lock the aggregate data polls
        # add this aggregate data to the existing data if it exists
        # if it exists then concatenate
        with self.aggregate_data_polls_short_lock:
            if self.aggregate_data_polls_short is not None:
                new_aggregate_data = pd.concat(
                    [self.aggregate_data_polls_short, new_aggregate_data],
                    ignore_index=True,
                )
            # if it doesnt then just use it as is
            # and reset the indices either way
            new_aggregate_data = new_aggregate_data.reset_index()
            new_aggregate_data = new_aggregate_data.drop(columns=["index"])

            # remove old data to make it the correct size
            num_polls_to_drop = len(new_aggregate_data) - AGGREGATE_SHORT_LENGTH
            # only drop polls if there is more data than the limit
            num_polls_to_drop = max(num_polls_to_drop, 0)

            new_aggregate_data = new_aggregate_data.iloc[num_polls_to_drop:]
            new_aggregate_data = new_aggregate_data.reset_index()
            new_aggregate_data = new_aggregate_data.drop(columns=["index"])

            # set aggregate data polls to the new dataframe
            self.aggregate_data_polls_short = new_aggregate_data

    def _update_raw_data(self, poll_df) -> None:
        """Updates `raw_data_polls` with poll data

        Updates raw data buffer with the contents of the received poll
        dataframe.
        """

        # updates the dataframe with the incoming data
        # uses lock to prevent race condition
        with self.raw_data_polls_lock:
            # special case for if this is the first poll
            if self.raw_data_polls is None:
                self.raw_data_polls = poll_df
            else:
                self.raw_data_polls = pd.concat(
                    [self.raw_data_polls, poll_df], ignore_index=True
                )

    def _update_data(self) -> None:
        """Handles polling, storing, and aggregating data

        1. Polls the subsystem, checks if it was successful.
        2. Parses it into a dataframe.
        3. Saves the raw data to the database.
        4. Updates the raw data buffer
        5. Aggregates the data with bins for short and long buffers.
        """

        response = self._poll_subsystem()

        if not response:
            return

        # check if data matches schema, log a warning and return if it doesnt
        if not self._validate_response(response):
            print(f"Warning: invalid response from {self.subsystem_url}")
            return


        poll_df = self._process_response(response)

        self._save_data_to_database(poll_df)

        self._update_raw_data(poll_df)

        self._update_aggregate_data()

    def _data_updater(self) -> None:
        """Updater thread which polls subsystem every fixed amount of time"""

        while self.is_updating:
            self._update_data()
            time.sleep(SUBSYSTEM_POLL_FREQUENCY_SECONDS)

    def get_raw_data(self) -> pd.DataFrame | None:
        """Handles getting raw data in a thread-safe manner"""

        with self.raw_data_polls_lock:
            return self.raw_data_polls

    def get_notes(self):
        """Returns the notes on the subsystem"""

        return self.notes

    def get_time_since_online_ms(self) -> int:
        """Returns how long since the subsystem was online"""

        time_since_online = time.time_ns() - self.last_receive_time
        time_since_online_ms = time_since_online // 1e6

        # if time since online is below the threshold
        # then return 0 indicating that it is online
        if time_since_online_ms < ONLINE_THRESHOLD_MS:
            return 0

        return time_since_online_ms

    def get_aggregate_data_short(self) -> dict | None:
        """Safely gets aggregate data from the short term dataframe"""

        with self.aggregate_data_polls_short_lock:
            if self.aggregate_data_polls_short is not None:
                return self.aggregate_data_polls_short
            return None

    def start_updating(self) -> None:
        """Starts the updater thread for polling the subsystem"""

        if self.updater_thread is not None and self.is_updating:
            print("Subsystem is already updating")
        else:
            self.is_updating = True
            self.updater_thread = threading.Thread(target=self._data_updater)
            self.updater_thread.start()

    def stop_updating(self) -> None:
        """Signals the updater thread to stop"""

        self.is_updating = False


class MicrophoneArray(SensorSubsystem):
    """Handles retrieving data from microphone array subsystems

    Attributes:
        subsystem_url: The URL for accessing the microphone array.
        raw_data_polls: A list for containing received raw data polls.
        aggregate_data_polls_short: A ring buffer of aggregate datapoints
            used for display and debugging on the dashboard.
        aggregate_data_polls_long: A ring buffer of very low frequency
            aggregate datapoints for display and debugging on the dashboard.
        is_connected: A boolean value for if the subsystem is connected.
            this is set if the request succeeds or not.
        is_muted: A boolean value for if the mic is currently muted.
    """

    def __init__(self, database_name, subsystem_url, notes):
        super().__init__(database_name, subsystem_url, notes)
        self.recording = False
        self.recording_lock = threading.Lock()

        # load schema from corresponding file
        with open("schemas/mic.json", "r") as f:
            self.schema = json.load(f)

    def _poll_subsystem(self, port=8080):
        return super()._poll_subsystem(port)

    def _process_response(self, response):
        with self.recording_lock:
            self.recording = response["isRecording"]
        return super()._process_response(response)

    def get_subsystem_type(self) -> str:
        """Returns the subsystem type"""

        return "mic"

    def get_recording_status(self) -> bool:
        """Returns if the subsystem is recording or not"""

        with self.recording_lock:
            return self.recording


class ForceSensitiveResistor(SensorSubsystem):
    """Handles retrieving data from force sensitive resistor subsystems

    Attributes:
        subsystem_url: The URL for accessing the microphone array.
        raw_data_polls: A list for containing received raw data polls.
        aggregate_data_polls_short: A ring buffer of aggregate datapoints
            used for display and debugging on the dashboard.
        aggregate_data_polls_long: A ring buffer of very low frequency
            aggregate datapoints for display and debugging on the dashboard.
        is_connected: A boolean value for if the subsystem is connected.
            this is set if the request succeeds or not.
    """

    def __init__(self, database_name, subsystem_url, notes):
        super().__init__(database_name, subsystem_url, notes)

        # load schema from corresponding file
        with open("schemas/fsr.json", "r") as f:
            self.schema = json.load(f)

    def get_subsystem_type(self) -> str:
        """Returns the subsystem type"""

        return "fsr"


class InertialMeasurementUnit(SensorSubsystem):
    """Handles retrieving data from microphone array subsystems

    Attributes:
        subsystem_url: The URL for accessing the microphone array.
        raw_data_polls: A list for containing received raw data polls.
        aggregate_data_polls_short: A ring buffer of aggregate datapoints
            used for display and debugging on the dashboard.
        aggregate_data_polls_long: A ring buffer of very low frequency
            aggregate datapoints for display and debugging on the dashboard.
        is_connected: A boolean value for if the subsystem is connected.
            this is set if the request succeeds or not.
        toothbrush_is_connected: A boolean value for if the toothbrush is
            currently connected or not.
        toothbrush_battery_percent: An integer value for how much charge is
            left on the toothbrush out of 100
    """

    def __init__(self, database_name, subsystem_url, notes) -> None:
        super().__init__(database_name, subsystem_url, notes)

        self.peripheral_data_lock = threading.Lock()
        self.peripheral_last_connect_time_ms = None
        self.peripheral_signal_strength_dbm = None

        # load schema from corresponding file
        with open("schemas/imu.json", "r") as f:
            self.schema = json.load(f)

    def _process_response(self, response) -> pd.DataFrame | None:
        incoming_datapolls = super()._process_response(response)
        if incoming_datapolls is None:
            return None

        # take out the last connect time and signal strength as well
        with self.peripheral_data_lock:
            self.peripheral_last_connect_time_ms = response["lastConnectTimeMs"]
            self.peripheral_signal_strength_dbm = response["signalStrengthDbm"]

        return incoming_datapolls

    def get_aggregate_data_short(self) -> pd.DataFrame | None:
        aggregate_data = super().get_aggregate_data_short()

        if aggregate_data is None:
            return None

        return aggregate_data.drop(columns=["batteryPercent"])

    def get_subsystem_type(self) -> str:
        """Returns the subsystem type"""

        return "imu"

    def get_peripheral_data(self) -> dict:
        """Returns a dict containing data about the associated peripheral"""

        aggregate_data = super().get_aggregate_data_short()
        if aggregate_data is None:
            return None

        mean_battery_percent = aggregate_data["batteryPercent"].mean()

        with self.peripheral_data_lock:
            peripheral_data = {
                # maybe consider "batteryVoltage" instead
                # and calculate percent on hub
                "batteryPercent": mean_battery_percent,
                "lastConnectTimeMs": self.peripheral_last_connect_time_ms,
                "signalStrengthDbm": self.peripheral_signal_strength_dbm,
            }
        return peripheral_data
