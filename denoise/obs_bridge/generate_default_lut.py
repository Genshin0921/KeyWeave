"""Generate independent coefficient data with the already verified host formula."""
import argparse
from pathlib import Path
import sys
import numpy as np
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from lut import coefficient_tables

p=argparse.ArgumentParser(description=__doc__);p.add_argument('output',type=Path);a=p.parse_args()
tables=np.concatenate(coefficient_tables(2,2,6)).astype('<i4')
temp=a.output.with_suffix(a.output.suffix+'.tmp')
tables.tofile(temp);temp.replace(a.output)
print(f'Generated {tables.size} int32 coefficients for observed parameters (2,2,6)')
