"""Record or compare an independently retained run receipt. No signature implied."""
import argparse
import json
import os
from pathlib import Path
import tempfile
from analyze_run import StrictError, load_run, load_json_blob


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path)
    parser.add_argument('--mode', choices=('host','qnx'), required=True)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument('--write', type=Path)
    action.add_argument('--verify', type=Path)
    args = parser.parse_args()
    try:
        root = args.run.resolve(strict=True)
        requested = args.write or args.verify
        if requested.is_symlink():
            raise StrictError('receipt path must not be a symbolic link')
        target = requested.resolve()
        if root == target or root in target.parents:
            raise StrictError('keep the receipt outside the evidence directory')
        receipt = load_run(root,args.mode)['receipt']
        if args.mode == 'qnx' and receipt['execution'] != 'COMPLETE':
            raise StrictError('final QNX receipt requires COMPLETE supervisor evidence')
        if args.verify:
            with target.open('rb') as stream:
                raw = stream.read(65537)
            if len(raw)>65536:
                raise StrictError('receipt exceeds size limit')
            observed = load_json_blob('receipt',raw)
            if json.dumps(observed,sort_keys=True)!=json.dumps(receipt,sort_keys=True):
                raise StrictError('receipt differs from current validated evidence')
        else:
            # Publish complete bytes without replacing an existing receipt.
            with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
                staged = Path(tmp)/'receipt'
                with staged.open('w',encoding='utf-8') as stream:
                    json.dump(receipt,stream,sort_keys=True,indent=2)
                    stream.write('\n')
                    stream.flush()
                    os.fsync(stream.fileno())
                os.link(staged,target)
        print('CONSISTENT',receipt['run_id'],receipt['execution'],receipt['sha256'])
        return 0
    except (OSError,ValueError,StrictError) as exc:
        print('Receipt rejected:',exc)
        return 2


if __name__ == '__main__':
    raise SystemExit(main())
