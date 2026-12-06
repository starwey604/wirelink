// [docs:zephyr_hello_schema]
message MoveJointRequest @id(20) {
  uint8 joint_id @id(1);
  int32 target_cdeg @id(2);
}
message MoveJointResponse @id(21) { int32 applied_cdeg @id(1); }
rpc MoveJoint(MoveJointRequest) -> MoveJointResponse;
node arm { serve MoveJoint; }
// [/docs:zephyr_hello_schema]
