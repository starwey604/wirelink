// [docs:telemetry_schema]
message JointState @id(10) {
  uint32 sample @id(1);
  int32 angle_cdeg @id(2);
}
node arm { send JointState; }
node dashboard { recv JointState; }
// [/docs:telemetry_schema]
