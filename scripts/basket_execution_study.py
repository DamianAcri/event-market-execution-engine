#!/usr/bin/env python3
"""Run chronological basket execution scenarios on an existing read-only capture."""
import argparse
import datetime
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import time


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def execution_policy(basket):
    return {'schema_version': 1, 'kind': 'chronological_basket_execution',
            'basket_policy_sha256': digest(basket), 'arrival_and_response_ms': [1, 10, 50, 100, 250],
            'minimum_margin_micro': 10000, 'max_attempts': 1000}


def register(root, basket, observation, binary):
    """Called by the observer before it starts the collector."""
    policy_path = root / 'execution-policy.json'
    registration = root / 'execution-registration.json'
    qualification = json.loads((root / 'preparation/qualification.json').read_bytes())
    policy_path.write_text(json.dumps(execution_policy(basket), indent=2) + '\n')
    registration.write_text(json.dumps({
        'registered_at': observation['registered_at'],
        'policy_sha256': digest(policy_path), 'binary_sha256': digest(binary),
        'runner_sha256': digest(Path(__file__)),
        'observation_plan_sha256': digest(root / 'observation-plan.json'),
        'expiry_cohorts': sorted({m['close_time'] for m in qualification['markets']}),
        'unit': 'full observation window; report each delay separately',
        'include_zero_attempt_windows': True,
        'endpoints': ['completed_baskets', 'censored_attempts', 'residual_inventory',
                      'conditional_net_micro', 'modeled_unwind_pnl_micro'],
    }, indent=2) + '\n')
    return registration, policy_path, binary.resolve(), Path(__file__).resolve()


def verified_registration(capture, binary):
    result = json.loads((capture / 'result.json').read_bytes())
    hashes = result.get('artifact_hashes', {})
    for name in ('execution-registration.json', 'execution-policy.json', 'observation-plan.json',
                 'observation-policy.json', 'collector-output.json', 'session/manifest.json', 'session/replay.json'):
        if digest(capture / name) != hashes.get(name):
            raise ValueError('capture_registration_binding_mismatch')
    registered = json.loads((capture / 'execution-registration.json').read_bytes())
    observation = json.loads((capture / 'observation-plan.json').read_bytes())
    collector = json.loads((capture / 'collector-output.json').read_bytes())
    if (result.get('planned_window_complete') is not True or result.get('usable') is not True or
            result.get('source_unchanged') is not True or collector.get('reason') != 'duration' or
            result['capture_monotonic_elapsed_seconds'] < observation['planned_duration_seconds'] or
            datetime.datetime.fromisoformat(registered['registered_at']) >
            datetime.datetime.fromisoformat(result['capture_started_at'])):
        raise ValueError('incomplete_registered_window')
    if (registered['observation_plan_sha256'] != hashes['observation-plan.json'] or
            registered['policy_sha256'] != hashes['execution-policy.json'] or
            registered['binary_sha256'] != digest(binary) or registered['runner_sha256'] != digest(Path(__file__)) or
            hashes['observation-policy.json'] != digest(capture / 'session/basket-policy.json')):
        raise ValueError('registered_inputs_changed')
    return registered


def run(capture, binary, output, *, prospective=False):
    capture, binary, output = Path(capture), Path(binary), Path(output)
    basket = capture / 'session/basket-policy.json'
    if not basket.is_file() or not binary.is_file():
        raise ValueError('missing_finalized_capture_or_binary')
    registration = verified_registration(capture, binary) if prospective else None
    output.mkdir(parents=True, exist_ok=False)
    policy = execution_policy(basket)
    write = lambda path, value: path.write_text(json.dumps(value, indent=2) + '\n')
    policy_path = output / 'policy.json'
    if prospective:
        shutil.copyfile(capture / 'execution-policy.json', policy_path)
        if (json.loads(policy_path.read_bytes()) != policy or digest(policy_path) != registration['policy_sha256']):
            raise ValueError('registered_policy_mismatch')
    else:
        write(policy_path, policy)
    plan = {'registered_at': datetime.datetime.now(datetime.timezone.utc).isoformat(),
            'exploratory_on_previously_analyzed_capture': not prospective, 'policy_sha256': digest(policy_path),
            'binary_sha256': digest(binary), 'runner_sha256': digest(Path(__file__)),
            'capture_manifest_sha256': digest(capture / 'session/manifest.json'),
            'orders_sent': 0, 'delay_is_measured_exchange_latency': False,
            'rules': ['Entry on new positive episode from continuous native control; no later peak selection.',
                      'One active basket per scenario; completed basket capital remains locked.',
                      'Native size search uses remaining capital and own consumed physical liquidity.',
                      'Same one-way arrival and acknowledgment delays; complete sequential arrivals are d, 3d, 5d.',
                      'Recheck total projected basket cost before each buy; IOC limit is current last required price.',
                      'Guard is a decision-time estimate, not a guarantee against later within-limit depth changes.',
                      'On partial buy or failed guard, attempt one IOC sale per acquired leg, then halt if residual remains.',
                      'Consumed physical level quantities persist across subsequent feed updates; no reset/reuse.',
                      'No settlement credits, market impact calibration or actual fill claim.'],
            'analysis_timeout_seconds': 600}
    if prospective:
        plan['registration'] = registration
    write(output / 'plan.json', plan)
    start = time.monotonic()
    with (output / 'trace.jsonl').open('xb') as stream:
        subprocess.run([str(binary.resolve()), str((capture / 'session').resolve()), str(policy_path.resolve())],
                       stdout=stream, check=True, timeout=600)
    last = None
    with (output / 'trace.jsonl').open() as stream:
        for line in stream:
            last = json.loads(line)
    if not last or last.get('type') != 'basket_execution_complete' or last.get('orders_sent') != 0:
        raise ValueError('execution_report_incomplete')
    if (digest(binary) != plan['binary_sha256'] or digest(policy_path) != plan['policy_sha256'] or
            digest(basket) != policy['basket_policy_sha256'] or
            digest(capture / 'session/manifest.json') != plan['capture_manifest_sha256']):
        raise ValueError('analysis_inputs_changed')
    if prospective:
        expected_delays = policy['arrival_and_response_ms']
        scenarios = last.get('scenarios', [])
        if (verified_registration(capture, binary) != registration or
                last.get('manifest_sha256') != plan['capture_manifest_sha256'] or
                last.get('policy_sha256') != plan['policy_sha256'] or
                last.get('basket_policy_sha256') != policy['basket_policy_sha256'] or
                last.get('continuity_failed') is not False or last.get('policy_expired') is not False or
                [s.get('arrival_delay_ms') for s in scenarios] != expected_delays or
                [s.get('response_delay_ms') for s in scenarios] != expected_delays or
                not all(s.get('cash_identity_verified') is True for s in scenarios)):
            raise ValueError('prospective_replay_mismatch')
    last.update(offline_processing_seconds=time.monotonic()-start,
                trace_sha256=digest(output / 'trace.jsonl'), registered_before_capture=prospective,
                capture_window_complete=json.loads((capture / 'result.json').read_text()).get('planned_window_complete') is True)
    write(output / 'report.json', last)
    return last


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--registered', action='store_true', help='Require a complete preregistered window')
    args = parser.parse_args()
    result = run(args.capture, args.binary, args.output, prospective=args.registered)
    for row in result['scenarios']:
        print(json.dumps(row, sort_keys=True))
    print('Offline report:', args.output / 'report.json')


if __name__ == '__main__':
    main()
