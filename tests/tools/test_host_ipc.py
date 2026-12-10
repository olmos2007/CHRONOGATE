"""Host IPC model only. No QNX kernel, native wire format or timing guarantees."""
import multiprocessing as mp
import pathlib,sys,time,statistics
sys.path.insert(0,str(pathlib.Path(__file__).resolve().parents[2]/'tools'))
import analyze_run as ar

def monitor(pipe):
    accepted=set()
    frames=0
    while True:
        key,size,attempt=pipe.recv()
        if key==-1:
            pipe.send((len(accepted),frames))
            continue
        if key%13==0 and attempt==0:
            pipe.send((key,'BUSY',0))
            continue
        assert key not in accepted
        accepted.add(key)
        frames+=size
        if key==4000:
            pipe.send((key,'COMMITTED',size))
            pipe.close()
            return
        pipe.send((key,'OK',size))

def run():
    client,server=mp.Pipe()
    worker=mp.Process(target=monitor,args=(server,))
    worker.start()
    server.close()
    lat=[]
    batches=[]
    ipc=[]
    frames=busy=0
    try:
        for key in range(4000):
            size=(1,8,16,32)[key%4]
            for attempt in range(2):
                start=time.perf_counter_ns()
                client.send((key,size,attempt))
                assert client.poll(5)
                received,status,n=client.recv()
                elapsed=time.perf_counter_ns()-start
                lat.append(elapsed)
                assert received==key
                code=2 if status=='BUSY' else 0
                row=dict(request_id=key,attempt=attempt,status=code)
                batches.append(dict(row,arrival_ns=start,frames=size,core_ns=0,handler_ns=0))
                ipc.append(dict(row,server_receive_ns=start,round_trip_ns=elapsed))
                if code:
                    assert n==0 and attempt==0
                    busy+=1
                    continue
                assert status=='OK' and n==size
                frames+=n
                break
            else:
                raise AssertionError('retry exhausted')
        # Synthetic timestamps and handler values exercise the report join only.
        report=ar.metrics('qnx',{},[],[],batches,ipc,{})
        assert report['ipc_rows_correlated']==f'{len(ipc)}/{len(ipc)}'
        assert report['ipc_rows_receive_stamp_mismatch']==0
        ipc[0]['server_receive_ns']+=1
        assert ar.metrics('qnx',{},[],[],batches,ipc,{})['ipc_rows_receive_stamp_mismatch']==1
        assert busy==308 and frames==57000
        client.send((-1,0,0))
        assert client.poll(5) and client.recv()==(4000,57000)
        client.send((4000,1,0))
        assert client.poll(5) and client.recv()==(4000,'COMMITTED',1)
        try:
            assert client.poll(5)
            client.recv()
        except (EOFError, BrokenPipeError):
            pass
        else:
            raise AssertionError('expected disconnect')
        worker.join(5)
        assert worker.exitcode==0
        print('HOST MODEL PASS: 4000 acknowledged batches, 57000 frames, 308 BUSY retries, disconnect detected, timestamp mismatch detected')
        print('Host pipe RTT microseconds median',statistics.median(lat)/1000,'p99',sorted(lat)[int(.99*len(lat))]/1000)
    finally:
        client.close()
        if worker.is_alive():
            worker.terminate()
        worker.join(5)
if __name__=='__main__':
    run()
