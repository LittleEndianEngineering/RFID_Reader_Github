import ast
from datetime import datetime, timezone
import importlib.util
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE / 'src'))
sys.path.insert(0, str(HERE / 'packaging'))
from customer_protocol import (manual_read_finished, empty_history_response, chart_tag_list,
                               tags_without_temperature, visible_chart_tags)
import launcher
import pandas as pd

DASHBOARD = HERE / 'src' / 'rfid_dashboard_configure_lightsleep_multibutton_S3_live_2Ant.py'
SOURCE = DASHBOARD.read_text(encoding='utf-8')
TREE = ast.parse(SOURCE)
ANT1 = '[RFID_RESULT] stored=true ant=ANT1 reading=1 ts=1785633185 tag=999 141004265912 temp=24.86°C'
ANT2 = '[RFID_RESULT] stored=true ant=ANT2 reading=2 ts=1785633190 tag=999 141004265913 temp=N/A'
DONE = '[MANUAL] RFID read complete count=2'


class State(dict):
    def __getattr__(self, key):
        return self[key]


class Clock:
    def __init__(self): self.now = 0
    def time(self):
        self.now += .02
        return self.now
    def sleep(self, delay): self.now += delay


class Serial:
    def __init__(self, clock, events=()):
        self.clock = clock
        self.events = list(events)
        self.writes = []
        self.resets = 0
        self.is_open = True
    def reset_input_buffer(self): self.resets += 1
    def write(self, value): self.writes.append(value)
    def flush(self): pass
    @property
    def in_waiting(self): return bool(self.events and self.clock.now >= self.events[0][0])
    def readline(self): return self.events.pop(0)[1].encode() + b'\n'


class CustomerProtocolTests(unittest.TestCase):
    def setUp(self):
        self.clock = Clock()
        self.state = State(esp32_rfidOnTime=5, selected_timezone='UTC')
        streamlit = mock.Mock(session_state=self.state)
        self.env = dict(st=streamlit, time=self.clock, re=re, datetime=datetime, timezone=timezone, pd=pd,
                        manual_read_finished=manual_read_finished,
                        DEFAULT_DASHBOARD_FETCH_TIMEOUT_SECONDS=60,
                        MIN_DASHBOARD_FETCH_TIMEOUT_SECONDS=10, MAX_DASHBOARD_FETCH_TIMEOUT_SECONDS=300,
                        SERIAL_EXCEPTIONS=(OSError, AttributeError), is_serial_valid=lambda ser: ser.is_open,
                        log_general_debug=lambda text: None, log_debug=lambda text: None,
                        _wake_serial=lambda ser: None)
        names = {'send_command', 'parse_readings', 'parse_live_readnow_results', 'read_is_pending',
                 'recover_pending_read', 'readings_to_dataframe', 'merge_live_view_dataframe',
                 'convert_timestamp_to_timezone', 'response_has_ok', 'response_has_error', 'test_connection'}
        nodes = [node for node in TREE.body if isinstance(node, ast.FunctionDef) and node.name in names]
        exec(compile(ast.Module(body=nodes, type_ignores=[]), str(DASHBOARD), 'exec'), self.env)

    def test_never_finishes_on_first_antenna_or_no_tag(self):
        for text in [ANT1, ANT2, '[RFID][ANT1] No tag detected during window', '[RFID][ANT2] Power OFF']:
            self.assertFalse(manual_read_finished(text))
        self.assertTrue(manual_read_finished(DONE))
        self.assertTrue(manual_read_finished('[MANUAL] RFID read skipped'))

    def test_dual_read_keeps_both_results_through_recovery(self):
        ser = Serial(self.clock, [(1, ANT1), (35, ANT2), (40, DONE)])
        response = self.env['send_command'](ser, 'readnow')
        self.assertIn(DONE, response)
        self.assertEqual([r['Antenna'] for r in self.env['parse_live_readnow_results'](response)], ['ANT1', 'ANT2'])
        self.assertFalse(self.state['read_pending'])
        self.assertEqual(ser.writes, [b'readnow\n'])

    def test_partial_read_blocks_further_commands_until_completion(self):
        ser = Serial(self.clock, [(1, ANT1), (60, ANT2), (60.1, DONE)])
        response = self.env['send_command'](ser, 'readnow')
        self.assertIn(ANT1, response)
        self.assertNotIn(DONE, response)
        self.assertTrue(self.env['read_is_pending'](ser))
        self.assertEqual(self.env['send_command'](ser, 'status'), '')
        self.assertEqual(ser.writes, [b'readnow\n'])
        resets = ser.resets
        self.clock.now = 61
        self.assertTrue(self.env['recover_pending_read'](ser))
        self.assertEqual(ser.resets, resets, 'Recovery must not discard unread bytes')
        self.assertEqual(list(self.state['last_df']['Antenna']), ['ANT1', 'ANT2'])
        self.assertEqual(self.state['read_now_latest_status'], 'readings')
        self.assertFalse(self.env['read_is_pending'](ser))

    def test_pending_read_does_not_block_a_new_connection(self):
        old = Serial(self.clock)
        self.env['send_command'](old, 'readnow')
        self.assertTrue(self.env['read_is_pending'](old))
        new = Serial(self.clock, [(self.clock.now + 1, DONE)])
        self.assertIn(DONE, self.env['send_command'](new, 'readnow'))

    def test_idle_skip_is_terminal(self):
        ser = Serial(self.clock, [(1, '[IDLE] Manual read blocked: Low SoC'), (1.1, '[MANUAL] RFID read skipped')])
        response = self.env['send_command'](ser, 'readnow')
        self.assertIn('skipped', response)
        self.assertLess(self.clock.now, 2)
        self.assertFalse(self.env['read_is_pending'](ser))

    def test_configuration_waits_for_delayed_ok(self):
        ser = Serial(self.clock, [(.2, '[CONFIG] Saved: periodicIntervalMs = 60000'), (2, 'OK')])
        response = self.env['send_command'](ser, 'set periodicIntervalMs 60000')
        self.assertTrue(self.env['response_has_ok'](response))

    def test_configuration_flash_error_cannot_be_overridden_by_ok(self):
        failed = '[CONFIG] Failed to open config file for writing'
        self.assertTrue(self.env['response_has_error'](failed + '\nOK'))
        self.assertFalse(self.env['response_has_ok'](failed + '\nOK'))
        ser = Serial(self.clock, [(1, failed), (1.1, 'OK')])
        self.assertIn(failed, self.env['send_command'](ser, 'set verbose 0'))
        self.assertLess(self.clock.now, 1.1)

    def test_valid_empty_history_is_distinct_from_truncation(self):
        self.assertTrue(empty_history_response('No readings stored.\n'))
        self.assertTrue(empty_history_response('[SERDBG] message\nNo readings stored.'))
        self.assertFalse(empty_history_response(''))
        self.assertFalse(empty_history_response('No readings stored.\n#1: truncated'))

    def test_history_and_live_formats_match_customer_firmware(self):
        stored = '---BEGIN_READINGS---\n#1: 2026-11-16 12:03:05, 999, 141004265912, 24.86°C, ANT1\n#2: 2026-11-16 12:03:09, 999, 141004265913, N/A, ANT2\n---END_READINGS---'
        self.assertEqual([r['Antenna'] for r in self.env['parse_readings'](stored)], ['ANT1', 'ANT2'])
        self.assertEqual([r['Antenna'] for r in self.env['parse_live_readnow_results'](ANT1+'\n'+ANT2)], ['ANT1', 'ANT2'])

    def test_customer_ui_has_no_experimental_commands_or_flash_prompt(self):
        self.assertNotIn('readant', SOURCE)
        self.assertNotIn('RFID_PROTOCOL_V2', SOURCE)
        self.assertNotIn('Flash the current firmware', SOURCE)
        self.assertIn('manual_read_finished(readnow_response)', SOURCE)


class LauncherTests(unittest.TestCase):
    def test_native_runtime_directories(self):
        with tempfile.TemporaryDirectory() as temp:
            home = Path(temp)
            cases = [
                ('darwin', {}, home / 'Library' / 'Application Support'),
                ('linux', {}, home / '.local' / 'share'),
                ('linux', {'XDG_DATA_HOME': str(home / 'xdg')}, home / 'xdg'),
                ('win32', {'LOCALAPPDATA': str(home / 'windows')}, home / 'windows'),
            ]
            for system, environment, base in cases:
                with mock.patch.object(launcher.sys, 'platform', system), \
                        mock.patch.object(launcher.Path, 'home', return_value=home), \
                        mock.patch.dict(launcher.os.environ, environment, clear=True):
                    self.assertEqual(launcher.runtime_directory(), base / 'EstablishmentLabs' / 'RFIDDashboard')

    def test_linux_browser_uses_system_libraries_and_restores_app_environment(self):
        for original in [None, '/system-libraries']:
            environment = {'LD_LIBRARY_PATH': '/frozen-libraries'}
            if original is not None:
                environment['LD_LIBRARY_PATH_ORIG'] = original
            observed = []
            with mock.patch.object(launcher.sys, 'platform', 'linux'), \
                    mock.patch.dict(launcher.os.environ, environment, clear=True), \
                    mock.patch.object(launcher.webbrowser, 'open', side_effect=lambda *a, **k: observed.append(launcher.os.environ.get('LD_LIBRARY_PATH')) or True):
                self.assertTrue(launcher.open_dashboard_browser('http://127.0.0.1:8501/'))
                self.assertEqual(observed, [original])
                self.assertEqual(launcher.os.environ['LD_LIBRARY_PATH'], '/frozen-libraries')
                self.assertFalse(launcher.open_dashboard_browser('https://example.com/'))

    def test_browser_failure_restores_frozen_library_path(self):
        with mock.patch.object(launcher.sys, 'platform', 'linux'), \
                mock.patch.dict(launcher.os.environ, {'LD_LIBRARY_PATH': '/frozen-libraries'}, clear=True), \
                mock.patch.object(launcher.webbrowser, 'open', side_effect=OSError('No browser')):
            with self.assertRaises(OSError):
                launcher.open_dashboard_browser('http://127.0.0.1:8501/')
            self.assertEqual(launcher.os.environ['LD_LIBRARY_PATH'], '/frozen-libraries')

    def test_windows_shutdown_closes_frozen_process_tree(self):
        process = mock.Mock(pid=1234)
        process.poll.return_value = None
        with mock.patch.object(launcher.sys, 'platform', 'win32'), \
                mock.patch.object(launcher.subprocess, 'CREATE_NO_WINDOW', 0x08000000, create=True), \
                mock.patch.object(launcher.subprocess, 'run') as run:
            launcher.stop_server(process)
        self.assertEqual(run.call_args.args[0][1:], ['/PID', '1234', '/T', '/F'])
        process.wait.assert_called_once()
        process.terminate.assert_not_called()

    def test_server_applies_requested_loopback_and_port(self):
        from streamlit import config
        with mock.patch('streamlit.web.bootstrap.run') as run:
            launcher.serve(12345)
        self.assertEqual(config.get_option('server.address'), '127.0.0.1')
        self.assertEqual(config.get_option('server.port'), 12345)
        self.assertTrue(config.get_option('server.headless'))
        self.assertFalse(config.get_option('browser.gatherUsageStats'))
        run.assert_called_once()

    def test_only_local_dashboard_urls_are_accepted(self):
        self.assertEqual(launcher.local_url('http://127.0.0.1:8501/'), 'http://127.0.0.1:8501/')
        for url in ['https://example.com/', 'http://127.0.0.1.evil.test:8501/', 'file:///C:/Windows', 'http://127.0.0.1:99999/']:
            self.assertIsNone(launcher.local_url(url))

    def test_lock_prevents_duplicate_dashboard_servers_and_releases(self):
        with tempfile.TemporaryDirectory() as temp:
            first = launcher.InstanceLock(Path(temp) / 'lock')
            second = launcher.InstanceLock(Path(temp) / 'lock')
            self.assertTrue(first.acquire())
            try:
                self.assertFalse(second.acquire())
            finally:
                first.close()
            self.assertTrue(second.acquire())
            second.close()

    def test_child_command_stays_on_loopback_server_path(self):
        command = launcher.child_command(12345)
        self.assertEqual(command[-3:], ['--serve', '--port', '12345'])
        self.assertTrue((launcher.resource_directory() / 'rfid_dashboard_configure_lightsleep_multibutton_S3_live_2Ant.py').is_file())
        self.assertTrue((launcher.resource_directory() / 'EB_logo.png').is_file())


TAG_SELECTOR_FUNCTIONS = ('_chart_item_key', '_on_chart_item_toggle', '_set_all_chart_items',
                          'render_chart_checkbox_selector', 'render_chart_filters')


def tag_selector_app_script():
    """A tiny Streamlit app that runs the dashboard's real tag-selector functions."""
    nodes = [n for n in TREE.body if isinstance(n, ast.FunctionDef) and n.name in TAG_SELECTOR_FUNCTIONS]
    functions = '\n\n'.join(ast.get_source_segment(SOURCE, n) for n in nodes)
    return ('import streamlit as st\n' + functions + '\n'
            'tags = st.session_state.get("test_tags", ["111", "222", "333"])\n'
            'render_chart_filters(["ANT1", "ANT2"], tags, {"333"})\n')


class ChartTagSelectionTests(unittest.TestCase):
    def test_tag_list_is_sorted_text_without_duplicates_or_blanks(self):
        self.assertEqual(chart_tag_list([222, '111', '222', ' ', 111]), ['111', '222'])

    def test_tags_with_only_na_temperature_are_detected(self):
        tags = ['111', '111', '222', '333']
        temps = [float('nan'), 25.1, 'N/A', None]
        self.assertEqual(tags_without_temperature(tags, temps), {'222', '333'})

    def test_hidden_tags_are_removed_and_new_tags_start_visible(self):
        self.assertEqual(visible_chart_tags(['111', '222', '444'], {'222'}), ['111', '444'])
        self.assertEqual(visible_chart_tags(['111'], None), ['111'])

    def test_chart_filters_rows_by_visible_tags_but_table_and_csv_use_full_data(self):
        self.assertIn("df_clean['Tag'].astype(str).isin(shown_tags) &", SOURCE)
        self.assertIn("df_clean['Antenna'].astype(str).isin(shown_antennas)", SOURCE)
        self.assertIn("csv = st.session_state['last_df'].to_csv(index=False)", SOURCE)
        self.assertIn("st.dataframe(df_display, use_container_width=True)", SOURCE)

    def test_checkbox_choices_persist_and_all_none_buttons_work(self):
        from streamlit.testing.v1 import AppTest
        at = AppTest.from_string(tag_selector_app_script()).run()
        self.assertFalse(at.exception)
        labels = [box.label for box in at.checkbox]
        self.assertEqual(labels, ['ANT1', 'ANT2', '111', '222', '333 (no temperature data)'])
        self.assertTrue(all(box.value for box in at.checkbox))

        at.checkbox(key='chart_tag_show_222').uncheck().run()
        self.assertEqual(at.session_state['chart_hidden_tags'], {'222'})
        at.run()  # a later rerun (for example a Live View update) keeps the choice
        self.assertFalse(at.checkbox(key='chart_tag_show_222').value)

        at.session_state['test_tags'] = ['111', '222', '333', '444']
        at.run()  # a newly seen tag starts checked; earlier choices stay
        self.assertTrue(at.checkbox(key='chart_tag_show_444').value)
        self.assertFalse(at.checkbox(key='chart_tag_show_222').value)

        tag_boxes = lambda: [box for box in at.checkbox if box.key.startswith('chart_tag_show_')]
        at.button(key='chart_tags_none').click().run()
        self.assertTrue(all(not box.value for box in tag_boxes()))
        at.button(key='chart_tags_all').click().run()
        self.assertTrue(all(box.value for box in tag_boxes()))
        self.assertEqual(at.session_state['chart_hidden_tags'], set())

    def test_antenna_checkboxes_persist_and_are_independent_of_tags(self):
        from streamlit.testing.v1 import AppTest
        at = AppTest.from_string(tag_selector_app_script()).run()
        at.checkbox(key='chart_antenna_show_ANT2').uncheck().run()
        self.assertEqual(at.session_state['chart_hidden_antennas'], {'ANT2'})
        at.run()
        self.assertFalse(at.checkbox(key='chart_antenna_show_ANT2').value)
        self.assertTrue(at.checkbox(key='chart_antenna_show_ANT1').value)
        at.button(key='chart_tags_none').click().run()  # tag buttons leave antennas alone
        self.assertFalse(at.checkbox(key='chart_antenna_show_ANT2').value)
        self.assertTrue(at.checkbox(key='chart_antenna_show_ANT1').value)
        self.assertEqual([b.key for b in at.button], ['chart_tags_all', 'chart_tags_none'])


if __name__ == '__main__':
    unittest.main()
