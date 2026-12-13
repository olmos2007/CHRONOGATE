## CHRONOGATE · Linux simulation

|Scenario|Batch cap|Windows|OK|Exceeded|Incomplete|Pressure|Decision|
|---|---:|---:|---:|---:|---:|---:|---|
|baseline|1|100|100|0|0|0|PASS_OBSERVED|
|baseline|8|100|100|0|0|0|PASS_OBSERVED|
|baseline|16|100|100|0|0|0|PASS_OBSERVED|
|baseline|32|100|100|0|0|0|PASS_OBSERVED|
|faults|1|100|91|1|8|0|FAIL|
|faults|8|100|91|1|8|0|FAIL|
|faults|16|100|91|1|8|0|FAIL|
|faults|32|100|91|1|8|0|FAIL|
|overflow|1|100|1|0|99|99|UNKNOWN|
|overflow|8|100|1|0|99|99|UNKNOWN|
|overflow|16|100|1|0|99|99|UNKNOWN|
|overflow|32|100|1|0|99|99|UNKNOWN|
|dense|1|8000|5598|2399|3|0|FAIL|
|dense|8|8000|5598|2399|3|0|FAIL|
|dense|16|8000|5598|2399|3|0|FAIL|
|dense|32|8000|5598|2399|3|0|FAIL|

FAIL means a detected signal violation. UNKNOWN means insufficient evidence. Pressure overlaps the outcome columns.

    PROFILE stub
    
