# Keep optional runners out of the default build, audit and verification plans.
def packages_for($platform):
  .platforms as $policy
  | .include
  | map(select(if $platform == "default" then $policy[.platform] == "required"
               else .platform == $platform end))
  | if length == 0 then error("No packages for \($platform) in this configuration") else . end;
